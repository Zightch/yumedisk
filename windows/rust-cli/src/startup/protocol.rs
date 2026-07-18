use reqwest::StatusCode;
use serde::Deserialize;
use url::Url;

const PROTOCOL_SCHEME: &str = "yumedisk";
const IMPORT_NETWORK_DISK_ACTION: &str = "import-network-disk";

#[derive(Debug, Clone, PartialEq, Eq)]
struct ProtocolRoute {
    entry_url: String,
}

#[derive(Debug, Clone, PartialEq, Eq, Deserialize)]
pub struct EntryPreview {
    pub display_name: String,
    pub server_url: String,
    pub claim_code: String,
    pub consume_url: String,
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

pub fn resolve_entry_preview(protocol_uri: &str) -> Result<EntryPreview, ProtocolError> {
    let route = parse_protocol_uri(protocol_uri)?;
    let mut preview = fetch_entry_preview(&route.entry_url)?;
    preview.server_url = ServerUrl::parse(&preview.server_url)
        .map_err(|_| {
            ProtocolError::new(
                "entry_server_url_invalid",
                None,
                Some(route.entry_url.clone()),
            )
        })?
        .to_string();
    Ok(preview)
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

fn fetch_entry_preview(entry_url: &str) -> Result<EntryPreview, ProtocolError> {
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

    response.json::<EntryPreview>().map_err(|_| {
        ProtocolError::new(
            "entry_json_invalid",
            Some(status.as_u16()),
            Some(entry_url.to_string()),
        )
    })
}

#[cfg(test)]
mod tests {
    use super::EntryPreview;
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
            let body = r#"{"display_name":"disk-a","server_url":"zydn://127.0.0.1:9736","claim_code":"claim-1","consume_url":"http://127.0.0.1:39081/api/browser-import/consume?token=abc"}"#;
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
        assert_eq!(
            preview,
            EntryPreview {
                display_name: "disk-a".to_string(),
                server_url: "zydn://127.0.0.1:9736".to_string(),
                claim_code: "claim-1".to_string(),
                consume_url: "http://127.0.0.1:39081/api/browser-import/consume?token=abc"
                    .to_string(),
            }
        );
    }
}
use network_core::config::ServerUrl;
