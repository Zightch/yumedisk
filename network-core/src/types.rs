use std::fmt;

use ring::digest;
use url::{Host, Url};

pub const MAX_DATA_PLANE_RAW_BYTES: usize = 64 * 1024;

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, PartialOrd, Ord)]
pub struct LogicalSessionId(u64);

impl LogicalSessionId {
    pub const fn new(value: u64) -> Self {
        Self(value)
    }

    pub const fn get(self) -> u64 {
        self.0
    }
}

impl From<u64> for LogicalSessionId {
    fn from(value: u64) -> Self {
        Self(value)
    }
}

impl fmt::Display for LogicalSessionId {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        self.0.fmt(f)
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ReconnectPolicy {
    Auto,
    Disabled,
}

impl ReconnectPolicy {
    pub const fn is_auto(self) -> bool {
        matches!(self, Self::Auto)
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct SessionMetadata {
    pub disk_size_bytes: u64,
    pub read_only: bool,
    pub backend_id: [u8; 16],
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum SessionLifecycleState {
    Opening = 1,
    Ready = 2,
    WaitingBinding = 3,
    Terminal = 4,
    Closed = 5,
}

impl SessionLifecycleState {
    pub const fn code(self) -> u8 {
        self as u8
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum SessionCloseReason {
    RouteLost,
    GatewayShutdown,
    UpstreamSessionClosed,
    ClientConnectionReplaced,
    NormalClose,
    ProtocolError,
    Other(u16),
}

impl SessionCloseReason {
    pub fn from_code(code: u16) -> Self {
        match code {
            crate::protocol::REASON_ROUTE_LOST => Self::RouteLost,
            crate::protocol::REASON_GATEWAY_SHUTDOWN => Self::GatewayShutdown,
            crate::protocol::REASON_UPSTREAM_SESSION_CLOSED => Self::UpstreamSessionClosed,
            crate::protocol::REASON_CLIENT_CONNECTION_REPLACED => Self::ClientConnectionReplaced,
            crate::protocol::REASON_NORMAL_CLOSE => Self::NormalClose,
            crate::protocol::REASON_PROTOCOL_ERROR => Self::ProtocolError,
            other => Self::Other(other),
        }
    }

    pub const fn code(self) -> u16 {
        match self {
            Self::RouteLost => crate::protocol::REASON_ROUTE_LOST,
            Self::GatewayShutdown => crate::protocol::REASON_GATEWAY_SHUTDOWN,
            Self::UpstreamSessionClosed => crate::protocol::REASON_UPSTREAM_SESSION_CLOSED,
            Self::ClientConnectionReplaced => crate::protocol::REASON_CLIENT_CONNECTION_REPLACED,
            Self::NormalClose => crate::protocol::REASON_NORMAL_CLOSE,
            Self::ProtocolError => crate::protocol::REASON_PROTOCOL_ERROR,
            Self::Other(code) => code,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum ServerScheme {
    Plain,
    Tls,
}

impl ServerScheme {
    const fn as_str(self) -> &'static str {
        match self {
            Self::Plain => "zydn",
            Self::Tls => "zydns",
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum ServerUrlParseError {
    Malformed,
    UnsupportedScheme,
    MissingHost,
    MissingPort,
    UserInfoNotAllowed,
    PathNotAllowed,
    QueryNotAllowed,
    FragmentNotAllowed,
    InvalidPort,
}

impl fmt::Display for ServerUrlParseError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        let text = match self {
            Self::Malformed => "malformed server URL",
            Self::UnsupportedScheme => "server URL scheme must be zydn or zydns",
            Self::MissingHost => "server URL requires a host",
            Self::MissingPort => "server URL requires an explicit port",
            Self::UserInfoNotAllowed => "server URL must not contain user info",
            Self::PathNotAllowed => "server URL must not contain a path",
            Self::QueryNotAllowed => "server URL must not contain a query",
            Self::FragmentNotAllowed => "server URL must not contain a fragment",
            Self::InvalidPort => "server URL port must be in 1..=65535",
        };
        f.write_str(text)
    }
}

impl std::error::Error for ServerUrlParseError {}

#[derive(Debug, Clone, PartialEq, Eq, Hash)]
pub struct ServerUrl {
    scheme: ServerScheme,
    host: String,
    port: u16,
    canonical: String,
}

impl ServerUrl {
    pub fn parse(input: &str) -> Result<Self, ServerUrlParseError> {
        if input.is_empty() || input.trim() != input || input.chars().any(char::is_whitespace) {
            return Err(ServerUrlParseError::Malformed);
        }
        let url = Url::parse(input).map_err(|_| ServerUrlParseError::Malformed)?;
        let scheme = match url.scheme() {
            "zydn" => ServerScheme::Plain,
            "zydns" => ServerScheme::Tls,
            _ => return Err(ServerUrlParseError::UnsupportedScheme),
        };
        if !url.username().is_empty() || url.password().is_some() {
            return Err(ServerUrlParseError::UserInfoNotAllowed);
        }
        if !url.path().is_empty() {
            return Err(ServerUrlParseError::PathNotAllowed);
        }
        if url.query().is_some() {
            return Err(ServerUrlParseError::QueryNotAllowed);
        }
        if url.fragment().is_some() {
            return Err(ServerUrlParseError::FragmentNotAllowed);
        }
        let port = url.port().ok_or(ServerUrlParseError::MissingPort)?;
        if port == 0 {
            return Err(ServerUrlParseError::InvalidPort);
        }
        let host = match url.host().ok_or(ServerUrlParseError::MissingHost)? {
            Host::Domain(domain) => {
                if domain.is_empty() {
                    return Err(ServerUrlParseError::MissingHost);
                }
                domain.to_ascii_lowercase()
            }
            Host::Ipv4(address) => address.to_string(),
            Host::Ipv6(address) => address.to_string(),
        };
        if host.is_empty() {
            return Err(ServerUrlParseError::MissingHost);
        }
        let display_host = if host.contains(':') {
            format!("[{host}]")
        } else {
            host.clone()
        };
        let canonical = format!("{}://{display_host}:{port}", scheme.as_str());
        Ok(Self {
            scheme,
            host,
            port,
            canonical,
        })
    }

    pub fn as_str(&self) -> &str {
        &self.canonical
    }

    pub const fn scheme(&self) -> ServerScheme {
        self.scheme
    }

    pub const fn is_tls(&self) -> bool {
        matches!(self.scheme, ServerScheme::Tls)
    }

    pub fn host(&self) -> &str {
        &self.host
    }

    pub fn host_for_tls(&self) -> &str {
        &self.host
    }

    pub const fn port(&self) -> u16 {
        self.port
    }
}

impl fmt::Display for ServerUrl {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(&self.canonical)
    }
}

#[derive(Clone, PartialEq, Eq)]
pub struct AuthCredentials {
    disk_id: String,
    auth_verifier: [u8; 64],
}

impl fmt::Debug for AuthCredentials {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("AuthCredentials")
            .field("disk_id", &self.disk_id)
            .field("auth_verifier", &"<redacted>")
            .finish()
    }
}

impl AuthCredentials {
    pub fn from_claim_code(claim_code: &str) -> Result<Self, crate::NetworkClientError> {
        if claim_code.len() < 80 || !claim_code.bytes().all(|byte| byte.is_ascii_alphanumeric()) {
            return Err(crate::NetworkClientError::InvalidArgument("claim_code"));
        }
        let digest = digest::digest(&digest::SHA512, claim_code.as_bytes());
        let mut auth_verifier = [0u8; 64];
        auth_verifier.copy_from_slice(digest.as_ref());
        Ok(Self {
            disk_id: claim_code[..16].to_owned(),
            auth_verifier,
        })
    }

    pub fn disk_id(&self) -> &str {
        &self.disk_id
    }

    pub(crate) fn disk_id_bytes(&self) -> Result<[u8; 16], crate::NetworkClientError> {
        let bytes = self.disk_id.as_bytes();
        if bytes.len() != 16 {
            return Err(crate::NetworkClientError::InvalidArgument("disk_id"));
        }
        let mut output = [0u8; 16];
        output.copy_from_slice(bytes);
        Ok(output)
    }

    pub(crate) fn auth_verifier(&self) -> &[u8; 64] {
        &self.auth_verifier
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn server_url_parses_and_canonicalizes_supported_schemes() {
        let plain = ServerUrl::parse("zydn://127.0.0.1:7000").unwrap();
        assert_eq!(plain.as_str(), "zydn://127.0.0.1:7000");
        assert!(!plain.is_tls());
        assert_eq!(plain.host(), "127.0.0.1");
        assert_eq!(plain.port(), 7000);

        let tls = ServerUrl::parse("ZYDNS://Example.COM:7443").unwrap();
        assert_eq!(tls.as_str(), "zydns://example.com:7443");
        assert!(tls.is_tls());
        assert_eq!(tls.host_for_tls(), "example.com");

        let ipv6 = ServerUrl::parse("zydn://[::1]:7000").unwrap();
        assert_eq!(ipv6.as_str(), "zydn://[::1]:7000");
        assert_eq!(ipv6.host(), "::1");
    }

    #[test]
    fn server_url_rejects_non_canonical_inputs() {
        assert_eq!(
            ServerUrl::parse("http://127.0.0.1:7000"),
            Err(ServerUrlParseError::UnsupportedScheme)
        );
        assert_eq!(
            ServerUrl::parse("zydn://127.0.0.1"),
            Err(ServerUrlParseError::MissingPort)
        );
        assert_eq!(
            ServerUrl::parse("zydn://127.0.0.1:0"),
            Err(ServerUrlParseError::InvalidPort)
        );
        assert_eq!(
            ServerUrl::parse("zydn://user@127.0.0.1:7000"),
            Err(ServerUrlParseError::UserInfoNotAllowed)
        );
        assert_eq!(
            ServerUrl::parse("zydn://127.0.0.1:7000/"),
            Err(ServerUrlParseError::PathNotAllowed)
        );
        assert_eq!(
            ServerUrl::parse("zydn://127.0.0.1:7000/a"),
            Err(ServerUrlParseError::PathNotAllowed)
        );
        assert_eq!(
            ServerUrl::parse("zydn://127.0.0.1:7000?x=1"),
            Err(ServerUrlParseError::QueryNotAllowed)
        );
        assert_eq!(
            ServerUrl::parse("zydn://127.0.0.1:7000#frag"),
            Err(ServerUrlParseError::FragmentNotAllowed)
        );
        assert_eq!(
            ServerUrl::parse(" zydn://127.0.0.1:7000"),
            Err(ServerUrlParseError::Malformed)
        );
    }

    #[test]
    fn claim_code_derives_disk_id_and_sha512_verifier() {
        let claim = format!("ABCDEFGHIJKLMNOP{}", "a".repeat(64));
        let credentials = AuthCredentials::from_claim_code(&claim).unwrap();
        assert_eq!(credentials.disk_id(), "ABCDEFGHIJKLMNOP");
        let expected = digest::digest(&digest::SHA512, claim.as_bytes());
        assert_eq!(credentials.auth_verifier().as_slice(), expected.as_ref());
        assert!(matches!(
            AuthCredentials::from_claim_code("short"),
            Err(crate::NetworkClientError::InvalidArgument("claim_code"))
        ));
        let invalid = format!("ABCDEFGHIJKLMNOP{}!", "a".repeat(63));
        assert!(AuthCredentials::from_claim_code(&invalid).is_err());
    }

    #[test]
    fn close_reason_roundtrips_known_and_unknown_codes() {
        for code in 1..=6u16 {
            assert_eq!(SessionCloseReason::from_code(code).code(), code);
        }
        assert_eq!(
            SessionCloseReason::from_code(42),
            SessionCloseReason::Other(42)
        );
        assert_eq!(SessionCloseReason::Other(42).code(), 42);
        assert_eq!(LogicalSessionId::new(7).get(), 7);
    }
}
