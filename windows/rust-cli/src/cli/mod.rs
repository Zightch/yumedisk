mod command;
mod host;
mod local;
mod shell;

use std::ffi::OsString;

use command::CliCommand;

pub fn run_from_env<I>(args: I) -> Result<(), String>
where
    I: IntoIterator<Item = OsString>,
{
    let command = command::parse_args(args)?;
    match command {
        CliCommand::Shell => shell::run_shell(),
    }
}
