use network_core::ServerUrl;
use reqwest::StatusCode;
use serde::Deserialize;
use url::Url;

const PROTOCOL_SCHEME: &str = "yumedisk";
const IMPORT_NETWORK_DISK_ACTION: &str = "import-network-disk";
const DIAGNOSTICS_ACTION: &str = "diagnostics";
const NETWORK_ACTION: &str = "network";
const RETRY_INVALID_NETWORK_DISKS_ACTION: &str = "retry-invalid-network-disks";

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum ProtocolAction {
    ImportNetworkDisk { entry_url: String },
    StartDiagnostics,
    StopDiagnostics,
    RetryInvalidNetworkDisks,
}

#[derive(Debug, Clone, PartialEq, Eq, Deserialize)]
pub struct EntryPreview<ConsumeUrl> {
    pub display_name: String,
    pub server_url: String,
    pub claim_code: String,
    pub consume_url: ConsumeUrl,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ProtocolError {
    reason: &'static str,
    status_code: Option<u16>,
    entry_url: Option<String>,
}

impl ProtocolError {
    pub fn new(reason: &'static str, status_code: Option<u16>, entry_url: Option<String>) -> Self {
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

pub fn parse_protocol_action(protocol_uri: &str) -> Result<ProtocolAction, ProtocolError> {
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
    match action.as_str() {
        IMPORT_NETWORK_DISK_ACTION => parse_import(&parsed),
        NETWORK_ACTION => {
            if parsed.host_str() != Some(NETWORK_ACTION) || !parsed.path().is_empty() {
                return Err(ProtocolError::new("invalid_network_action", None, None));
            }
            let mut pairs = parsed.query_pairs();
            let is_exact = pairs.next().is_some_and(|(key, value)| {
                key == "action" && value == RETRY_INVALID_NETWORK_DISKS_ACTION
            }) && pairs.next().is_none();
            if is_exact {
                Ok(ProtocolAction::RetryInvalidNetworkDisks)
            } else {
                Err(ProtocolError::new("invalid_network_action", None, None))
            }
        }
        DIAGNOSTICS_ACTION => match parsed
            .query_pairs()
            .find_map(|(key, value)| (key == "action").then(|| value.into_owned()))
            .as_deref()
        {
            Some("start") => Ok(ProtocolAction::StartDiagnostics),
            Some("stop") => Ok(ProtocolAction::StopDiagnostics),
            _ => Err(ProtocolError::new("invalid_diagnostics_action", None, None)),
        },
        _ => Err(ProtocolError::new(
            "unsupported_protocol_action",
            None,
            None,
        )),
    }
}

fn parse_import(parsed: &Url) -> Result<ProtocolAction, ProtocolError> {
    let entry_url = parsed
        .query_pairs()
        .find_map(|(key, value)| (key == "entry").then(|| value.into_owned()))
        .ok_or_else(|| ProtocolError::new("missing_entry", None, None))?;
    let entry_parsed = Url::parse(&entry_url)
        .map_err(|_| ProtocolError::new("invalid_entry_url", None, Some(entry_url.clone())))?;
    match entry_parsed.scheme() {
        "http" | "https" => Ok(ProtocolAction::ImportNetworkDisk { entry_url }),
        _ => Err(ProtocolError::new(
            "invalid_entry_url",
            None,
            Some(entry_url),
        )),
    }
}

pub fn fetch_entry_preview<ConsumeUrl: serde::de::DeserializeOwned>(
    entry_url: &str,
) -> Result<EntryPreview<ConsumeUrl>, ProtocolError> {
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

    let mut preview = response.json::<EntryPreview<ConsumeUrl>>().map_err(|_| {
        ProtocolError::new(
            "entry_json_invalid",
            Some(status.as_u16()),
            Some(entry_url.to_string()),
        )
    })?;
    preview.server_url = ServerUrl::parse(&preview.server_url)
        .map_err(|_| {
            ProtocolError::new("entry_server_url_invalid", None, Some(entry_url.to_owned()))
        })?
        .to_string();
    Ok(preview)
}

#[cfg(test)]
mod tests;
