use std::ffi::OsString;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct StartupArgs {
    protocol_uri: Option<String>,
}

impl StartupArgs {
    pub fn protocol_uri(&self) -> Option<&str> {
        self.protocol_uri.as_deref()
    }
}

pub fn parse_from_env<I>(args: I) -> Result<StartupArgs, String>
where
    I: IntoIterator<Item = OsString>,
{
    let mut args = args
        .into_iter()
        .map(|value| {
            value
                .into_string()
                .map_err(|_| "non-utf8-argument".to_string())
        })
        .collect::<Result<Vec<_>, _>>()?
        .into_iter();

    let _program = args.next();
    let protocol_uri = match (args.next(), args.next()) {
        (None, None) => None,
        (Some(uri), None) if uri.starts_with("yumedisk://") => Some(uri),
        (Some(unexpected), None) => {
            return Err(format!(
                "tauri-client only accepts a single yumedisk:// startup argument: {}",
                unexpected
            ));
        }
        (_, Some(unexpected)) => {
            return Err(format!(
                "tauri-client only accepts a single yumedisk:// startup argument: {}",
                unexpected
            ));
        }
    };

    Ok(StartupArgs { protocol_uri })
}

#[cfg(test)]
mod tests {
    use super::StartupArgs;
    use super::parse_from_env;
    use std::ffi::OsString;

    #[test]
    fn defaults_to_normal_startup_when_no_protocol_argument_is_provided() {
        let args =
            parse_from_env(vec![OsString::from("tauri-client")]).expect("parse should succeed");
        assert_eq!(args, StartupArgs { protocol_uri: None });
    }

    #[test]
    fn accepts_single_protocol_argument() {
        let args = parse_from_env(vec![
            OsString::from("tauri-client"),
            OsString::from("yumedisk://import-network-disk?entry=http%3A%2F%2F127.0.0.1"),
        ])
        .expect("parse should succeed");
        assert_eq!(
            args,
            StartupArgs {
                protocol_uri: Some(
                    "yumedisk://import-network-disk?entry=http%3A%2F%2F127.0.0.1".to_string()
                ),
            }
        );
    }

    #[test]
    fn rejects_non_protocol_argument() {
        let error = parse_from_env(vec![
            OsString::from("tauri-client"),
            OsString::from("dev-mode"),
        ])
        .expect_err("parse should fail");
        assert_eq!(
            error,
            "tauri-client only accepts a single yumedisk:// startup argument: dev-mode"
        );
    }

    #[test]
    fn rejects_multiple_startup_arguments() {
        let error = parse_from_env(vec![
            OsString::from("tauri-client"),
            OsString::from("yumedisk://import-network-disk?entry=http%3A%2F%2F127.0.0.1"),
            OsString::from("extra"),
        ])
        .expect_err("parse should fail");
        assert_eq!(
            error,
            "tauri-client only accepts a single yumedisk:// startup argument: extra"
        );
    }
}
