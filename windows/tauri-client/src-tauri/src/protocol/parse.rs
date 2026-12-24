//! `yumedisk://` URI parsing.

use url::Url;

use super::types::ProtocolAction;
use super::types::ProtocolError;
use super::types::ProtocolRoute;

const PROTOCOL_SCHEME: &str = "yumedisk";
const IMPORT_NETWORK_DISK_ACTION: &str = "import-network-disk";
const DIAGNOSTICS_ACTION: &str = "diagnostics";
const NETWORK_ACTION: &str = "network";
const RETRY_INVALID_NETWORK_DISKS_ACTION: &str = "retry-invalid-network-disks";

pub fn parse_protocol_uri(protocol_uri: &str) -> Result<ProtocolRoute, ProtocolError> {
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
        IMPORT_NETWORK_DISK_ACTION => Ok(ProtocolAction::ImportNetworkDisk),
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
