use std::thread;
use std::time::{SystemTime, UNIX_EPOCH};

use reqwest::StatusCode;
use serde::Deserialize;
use tauri::{AppHandle, Emitter, Manager};
use url::Url;

use crate::commands::window;
use crate::state::browser_import_preview::{
    BrowserImportPreviewResolvedItemData, BrowserImportPreviewStackSnapshot,
};
use crate::state::client_state::ClientState;

pub const BROWSER_IMPORT_PREVIEW_STACK_CHANGED_EVENT: &str = "browser-import-preview-stack-changed";

const PROTOCOL_SCHEME: &str = "yumedisk";
const IMPORT_NETWORK_DISK_ACTION: &str = "import-network-disk";

#[derive(Debug, Clone, PartialEq, Eq)]
struct ProtocolRoute {
    entry_url: String,
}

#[derive(Debug, Clone, PartialEq, Eq, Deserialize)]
struct EntryPreviewResponse {
    display_name: String,
    server_addr: String,
    claim_code: String,
    consume_url: String,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ProtocolError {
    reason: &'static str,
    status_code: Option<u16>,
    entry_url: Option<String>,
}

impl ProtocolError {
    fn new(reason: &'static str, status_code: Option<u16>, entry_url: Option<String>) -> Self {
        Self {
            reason,
            status_code,
            entry_url,
        }
    }

    pub fn reason(&self) -> &'static str {
        self.reason
    }

    pub fn status_code(&self) -> Option<u16> {
        self.status_code
    }

    pub fn entry_url(&self) -> Option<&str> {
        self.entry_url.as_deref()
    }
}

pub fn handle_protocol_activation(app: AppHandle, protocol_uri: String) {
    let Some(state) = app.try_state::<ClientState>() else {
        return;
    };
    let activation_sequence = state.reserve_browser_import_activation_sequence();
    let app_for_worker = app.clone();

    thread::spawn(move || match resolve_entry_preview(&protocol_uri) {
        Ok(preview) => {
            let snapshot = {
                let Some(state) = app_for_worker.try_state::<ClientState>() else {
                    return;
                };
                state.insert_resolved_browser_import_preview(activation_sequence, preview)
            };

            let app_for_main = app_for_worker.clone();
            let app_for_main_closure = app_for_main.clone();
            let _ = app_for_main.run_on_main_thread(move || {
                let _ = window::request_or_show_main_window(&app_for_main_closure);
                if let Some(snapshot) = snapshot {
                    emit_browser_import_preview_stack_changed(&app_for_main_closure, &snapshot);
                }
            });
        }
        Err(error) => log_protocol_error(&error),
    });
}

pub fn emit_visible_preview_stack_if_needed(app: &AppHandle, state: &ClientState) {
    let snapshot = state.visible_browser_import_preview_stack();
    if snapshot.entries.is_empty() {
        return;
    }
    emit_browser_import_preview_stack_changed(app, &snapshot);
}

pub fn emit_browser_import_preview_stack_changed(
    app: &AppHandle,
    snapshot: &BrowserImportPreviewStackSnapshot,
) {
    let _ = app.emit(BROWSER_IMPORT_PREVIEW_STACK_CHANGED_EVENT, snapshot.clone());
}

pub fn resolve_entry_preview(
    protocol_uri: &str,
) -> Result<BrowserImportPreviewResolvedItemData, ProtocolError> {
    let route = parse_protocol_uri(protocol_uri)?;
    let entry_preview = fetch_entry_preview(&route.entry_url)?;
    Ok(BrowserImportPreviewResolvedItemData {
        source_uri: protocol_uri.to_string(),
        entry_url: route.entry_url,
        display_name: entry_preview.display_name,
        server_addr: entry_preview.server_addr,
        claim_code: entry_preview.claim_code,
        consume_url: entry_preview.consume_url,
        received_at_ms: current_time_millis(),
    })
}

fn parse_protocol_uri(protocol_uri: &str) -> Result<ProtocolRoute, ProtocolError> {
    let parsed = Url::parse(protocol_uri)
        .map_err(|_| ProtocolError::new("invalid_protocol_uri", None, None))?;
    if parsed.scheme() != PROTOCOL_SCHEME {
        return Err(ProtocolError::new("invalid_protocol_uri", None, None));
    }

    let action = parsed
        .host_str()
        .filter(|value| !value.is_empty())
        .map(ToOwned::to_owned)
        .unwrap_or_else(|| parsed.path().trim_matches('/').to_string());
    if action != IMPORT_NETWORK_DISK_ACTION {
        return Err(ProtocolError::new(
            "unsupported_protocol_action",
            None,
            None,
        ));
    }

    let entry_url = parsed
        .query_pairs()
        .find_map(|(key, value)| (key == "entry").then(|| value.into_owned()))
        .ok_or_else(|| ProtocolError::new("missing_entry", None, None))?;
    let entry_parsed = Url::parse(&entry_url)
        .map_err(|_| ProtocolError::new("invalid_entry_url", None, Some(entry_url.clone())))?;
    match entry_parsed.scheme() {
        "http" | "https" => Ok(ProtocolRoute { entry_url }),
        _ => Err(ProtocolError::new(
            "invalid_entry_url",
            None,
            Some(entry_url),
        )),
    }
}

fn fetch_entry_preview(entry_url: &str) -> Result<EntryPreviewResponse, ProtocolError> {
    let client = reqwest::blocking::Client::builder().build().map_err(|_| {
        ProtocolError::new("entry_request_failed", None, Some(entry_url.to_string()))
    })?;
    let response = client.get(entry_url).send().map_err(|error| {
        ProtocolError::new(
            "entry_request_failed",
            error.status().map(|status| StatusCode::as_u16(&status)),
            Some(entry_url.to_string()),
        )
    })?;
    let status = response.status();
    if !status.is_success() {
        return Err(ProtocolError::new(
            "entry_http_status",
            Some(status.as_u16()),
            Some(entry_url.to_string()),
        ));
    }

    response.json::<EntryPreviewResponse>().map_err(|_| {
        ProtocolError::new(
            "entry_json_invalid",
            Some(status.as_u16()),
            Some(entry_url.to_string()),
        )
    })
}

fn current_time_millis() -> u64 {
    let Ok(duration) = SystemTime::now().duration_since(UNIX_EPOCH) else {
        return 0;
    };
    duration.as_millis().min(u64::MAX as u128) as u64
}

fn log_protocol_error(error: &ProtocolError) {
    eprintln!(
        "browser_import_preview_error reason=\"{}\" status={} entry=\"{}\"",
        error.reason(),
        error.status_code().unwrap_or_default(),
        error.entry_url().unwrap_or("-"),
    );
}

#[cfg(test)]
mod tests {
    use super::parse_protocol_uri;
    use super::resolve_entry_preview;
    use std::io::{Read, Write};
    use std::net::TcpListener;
    use std::thread;

    #[test]
    fn parses_import_network_disk_protocol_uri() {
        let route = parse_protocol_uri(
            "yumedisk://import-network-disk?entry=http%3A%2F%2F127.0.0.1%3A39081%2Fapi%2Fbrowser-import%2Fentry%3Ftoken%3Dabc",
        )
        .expect("route should parse");
        assert_eq!(
            route.entry_url,
            "http://127.0.0.1:39081/api/browser-import/entry?token=abc"
        );
    }

    #[test]
    fn rejects_protocol_uri_without_entry() {
        let error = parse_protocol_uri("yumedisk://import-network-disk")
            .expect_err("route should reject missing entry");
        assert_eq!(error.reason(), "missing_entry");
    }

    #[test]
    fn resolves_entry_preview_from_http_endpoint() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
        let address = listener.local_addr().expect("address should exist");
        thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("accept should succeed");
            let mut request = [0_u8; 2048];
            let _ = stream.read(&mut request);
            let body = r#"{"display_name":"disk-a","server_addr":"127.0.0.1:9736","claim_code":"claim-1","consume_url":"http://127.0.0.1:39081/api/browser-import/consume?token=abc"}"#;
            let response = format!(
                "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                body.len(),
                body
            );
            stream
                .write_all(response.as_bytes())
                .expect("response should write");
        });
        let protocol_uri = format!(
            "yumedisk://import-network-disk?entry={}",
            url::form_urlencoded::byte_serialize(
                format!("http://{}/api/browser-import/entry?token=abc", address).as_bytes()
            )
            .collect::<String>()
        );

        let preview = resolve_entry_preview(&protocol_uri).expect("preview should resolve");
        assert_eq!(preview.display_name, "disk-a");
        assert_eq!(preview.server_addr, "127.0.0.1:9736");
        assert_eq!(preview.claim_code, "claim-1");
        assert_eq!(
            preview.consume_url,
            "http://127.0.0.1:39081/api/browser-import/consume?token=abc"
        );
        assert_eq!(
            preview.entry_url,
            format!("http://{}/api/browser-import/entry?token=abc", address)
        );
        assert_eq!(preview.source_uri, protocol_uri);
    }
}
