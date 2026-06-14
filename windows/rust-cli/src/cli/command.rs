use std::ffi::OsString;

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum CliCommand {
    Shell,
}

pub fn parse_args<I>(args: I) -> Result<CliCommand, String>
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
    if let Some(unexpected) = args.next() {
        return Err(format!(
            "rust-cli does not accept startup arguments: {}",
            unexpected
        ));
    }

    Ok(CliCommand::Shell)
}

#[cfg(test)]
mod tests {
    use super::CliCommand;
    use super::parse_args;
    use std::ffi::OsString;

    #[test]
    fn defaults_to_shell_when_no_command_is_provided() {
        let command = parse_args(vec![OsString::from("rust-cli")]).expect("parse should succeed");
        assert_eq!(command, CliCommand::Shell);
    }

    #[test]
    fn rejects_startup_arguments() {
        let error = parse_args(vec![OsString::from("rust-cli"), OsString::from("auth")])
            .expect_err("parse should fail");
        assert_eq!(error, "rust-cli does not accept startup arguments: auth");
    }
}
