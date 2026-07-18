use std::error::Error;
use std::fmt;
use std::str::FromStr;

use url::Host;
use url::Url;

#[derive(Clone, Debug, PartialEq, Eq, Hash)]
pub struct ServerUrl {
    canonical: String,
    address: String,
    server_name: String,
    tls_enabled: bool,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ServerUrlError {
    Empty,
    InvalidUrl,
    UnsupportedScheme,
    UserInfoNotAllowed,
    ExtensionNotAllowed,
    HostRequired,
    PortRequired,
    InvalidPort,
}

impl ServerUrl {
    pub fn parse(value: &str) -> Result<Self, ServerUrlError> {
        let value = value.trim();
        if value.is_empty() {
            return Err(ServerUrlError::Empty);
        }

        let parsed = Url::parse(value).map_err(|_| ServerUrlError::InvalidUrl)?;
        let tls_enabled = match parsed.scheme() {
            "zydn" => false,
            "zydns" => true,
            _ => return Err(ServerUrlError::UnsupportedScheme),
        };
        if !parsed.username().is_empty() || parsed.password().is_some() {
            return Err(ServerUrlError::UserInfoNotAllowed);
        }

        let scheme_separator = value.find("://").ok_or(ServerUrlError::InvalidUrl)? + 3;
        if value[scheme_separator..]
            .bytes()
            .any(|byte| matches!(byte, b'/' | b'?' | b'#'))
        {
            return Err(ServerUrlError::ExtensionNotAllowed);
        }

        let host = parsed.host().ok_or(ServerUrlError::HostRequired)?;
        let port = parsed.port().ok_or(ServerUrlError::PortRequired)?;
        if port == 0 {
            return Err(ServerUrlError::InvalidPort);
        }

        let (address, server_name) = match host {
            Host::Domain(domain) => {
                let domain = domain.to_ascii_lowercase();
                (format!("{domain}:{port}"), domain)
            }
            Host::Ipv4(host) => {
                let host = host.to_string();
                (format!("{host}:{port}"), host)
            }
            Host::Ipv6(host) => {
                let host = host.to_string();
                (format!("[{host}]:{port}"), host)
            }
        };
        let canonical = format!("{}://{address}", parsed.scheme());

        Ok(Self {
            canonical,
            address,
            server_name,
            tls_enabled,
        })
    }

    pub fn as_str(&self) -> &str {
        &self.canonical
    }

    pub fn address(&self) -> &str {
        &self.address
    }

    pub fn server_name(&self) -> &str {
        &self.server_name
    }

    pub fn tls_enabled(&self) -> bool {
        self.tls_enabled
    }
}

impl fmt::Display for ServerUrl {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        formatter.write_str(self.as_str())
    }
}

impl FromStr for ServerUrl {
    type Err = ServerUrlError;

    fn from_str(value: &str) -> Result<Self, Self::Err> {
        Self::parse(value)
    }
}

impl fmt::Display for ServerUrlError {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        formatter.write_str(match self {
            Self::Empty => "server-url-empty",
            Self::InvalidUrl => "server-url-invalid",
            Self::UnsupportedScheme => "server-url-unsupported-scheme",
            Self::UserInfoNotAllowed => "server-url-userinfo-not-allowed",
            Self::ExtensionNotAllowed => "server-url-extension-not-allowed",
            Self::HostRequired => "server-url-host-required",
            Self::PortRequired => "server-url-port-required",
            Self::InvalidPort => "server-url-port-invalid",
        })
    }
}

impl Error for ServerUrlError {}

#[cfg(test)]
mod tests {
    use super::ServerUrl;
    use super::ServerUrlError;

    #[test]
    fn parses_supported_server_urls_and_exposes_connection_parts() {
        let plain = ServerUrl::parse("zydn://EXAMPLE.com:9736").expect("URL should parse");
        assert_eq!(plain.as_str(), "zydn://example.com:9736");
        assert_eq!(plain.address(), "example.com:9736");
        assert_eq!(plain.server_name(), "example.com");
        assert!(!plain.tls_enabled());

        let tls = ServerUrl::parse("zydns://[2001:db8::1]:9736").expect("URL should parse");
        assert_eq!(tls.as_str(), "zydns://[2001:db8::1]:9736");
        assert_eq!(tls.address(), "[2001:db8::1]:9736");
        assert_eq!(tls.server_name(), "2001:db8::1");
        assert!(tls.tls_enabled());
    }

    #[test]
    fn scheme_is_part_of_the_connection_key() {
        let plain = ServerUrl::parse("zydn://127.0.0.1:9736").unwrap();
        let tls = ServerUrl::parse("zydns://127.0.0.1:9736").unwrap();
        assert_ne!(plain, tls);
        assert_ne!(plain.as_str(), tls.as_str());
        assert_eq!(plain.address(), tls.address());
    }

    #[test]
    fn rejects_url_extensions_and_userinfo() {
        for value in [
            "zydn://127.0.0.1:9736/",
            "zydn://127.0.0.1:9736/path",
            "zydn://127.0.0.1:9736?key=value",
            "zydn://127.0.0.1:9736#fragment",
        ] {
            assert_eq!(
                ServerUrl::parse(value),
                Err(ServerUrlError::ExtensionNotAllowed),
                "{value} should be rejected"
            );
        }
        assert_eq!(
            ServerUrl::parse("zydn://user@127.0.0.1:9736"),
            Err(ServerUrlError::UserInfoNotAllowed)
        );
    }

    #[test]
    fn rejects_missing_parts_and_unsupported_schemes() {
        assert_eq!(ServerUrl::parse(""), Err(ServerUrlError::Empty));
        assert_eq!(
            ServerUrl::parse("https://127.0.0.1:9736"),
            Err(ServerUrlError::UnsupportedScheme)
        );
        assert_eq!(
            ServerUrl::parse("zydn://127.0.0.1"),
            Err(ServerUrlError::PortRequired)
        );
        assert_eq!(
            ServerUrl::parse("zydn://127.0.0.1:0"),
            Err(ServerUrlError::InvalidPort)
        );
    }
}
