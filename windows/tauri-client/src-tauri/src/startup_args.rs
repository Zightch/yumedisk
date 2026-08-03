use std::ffi::OsString;
use std::path::PathBuf;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct StartupArgs {
    protocol_uri: Option<String>,
    log_directory: Option<PathBuf>,
}

impl StartupArgs {
    pub fn protocol_uri(&self) -> Option<&str> {
        self.protocol_uri.as_deref()
    }

    pub fn log_directory(&self) -> Option<&std::path::Path> {
        self.log_directory.as_deref()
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
    let protocol_argument = args.next();
    let log_directory = args.next();
    if let Some(unexpected) = args.next() {
        return Err(format!(
            "tauri-client accepts [yumedisk://] [log_dir], unexpected argument: {}",
            unexpected
        ));
    }

    let protocol_uri = protocol_argument
        .map(|uri| {
            if uri.is_empty() {
                return Ok(None);
            }
            if uri.starts_with("yumedisk://") {
                return Ok(Some(uri));
            }
            Err(format!(
                "tauri-client startup protocol must use yumedisk://: {}",
                uri
            ))
        })
        .transpose()?
        .flatten();

    let log_directory = log_directory
        .map(|directory| {
            if directory.is_empty() {
                return Err("tauri-client log_dir must not be empty".to_string());
            }
            Ok(PathBuf::from(directory))
        })
        .transpose()?;

    Ok(StartupArgs {
        protocol_uri,
        log_directory,
    })
}

#[cfg(test)]
mod tests {
    use super::StartupArgs;
    use super::parse_from_env;
    use std::ffi::OsString;
    use std::path::PathBuf;

    #[test]
    fn defaults_to_normal_startup_when_no_protocol_argument_is_provided() {
        let args =
            parse_from_env(vec![OsString::from("tauri-client")]).expect("parse should succeed");
        assert_eq!(
            args,
            StartupArgs {
                protocol_uri: None,
                log_directory: None,
            }
        );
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
                log_directory: None,
            }
        );
    }

    #[test]
    fn accepts_empty_protocol_and_log_directory() {
        let args = parse_from_env(vec![
            OsString::from("tauri-client"),
            OsString::from(""),
            OsString::from("C:\\temp\\yumedisk-logs"),
        ])
        .expect("parse should succeed");
        assert_eq!(
            args,
            StartupArgs {
                protocol_uri: None,
                log_directory: Some(PathBuf::from("C:\\temp\\yumedisk-logs")),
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
            "tauri-client startup protocol must use yumedisk://: dev-mode"
        );
    }

    #[test]
    fn rejects_multiple_startup_arguments() {
        let error = parse_from_env(vec![
            OsString::from("tauri-client"),
            OsString::from("yumedisk://import-network-disk?entry=http%3A%2F%2F127.0.0.1"),
            OsString::from("C:\\temp\\yumedisk-logs"),
            OsString::from("extra"),
        ])
        .expect_err("parse should fail");
        assert_eq!(
            error,
            "tauri-client accepts [yumedisk://] [log_dir], unexpected argument: extra"
        );
    }
}
