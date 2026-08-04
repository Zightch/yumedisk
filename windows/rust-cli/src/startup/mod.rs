mod args;
mod protocol;
mod single_instance;

use std::ffi::OsString;
use std::io::Write;

use args::StartupArgs;
use single_instance::InstanceAction;

pub fn run_from_env<I>(args: I) -> Result<(), String>
where
    I: IntoIterator<Item = OsString>,
{
    let startup_args = args::parse_from_env(args)?;
    match single_instance::acquire_or_forward(startup_args.protocol_uri())? {
        InstanceAction::Exit => Ok(()),
        InstanceAction::Primary(primary_instance) => {
            run_primary_instance(primary_instance, startup_args)
        }
    }
}

fn run_primary_instance(
    primary_instance: single_instance::PrimaryInstance,
    startup_args: StartupArgs,
) -> Result<(), String> {
    let listener = primary_instance.start_activation_listener(handle_protocol_activation)?;
    crate::diagnostics::install()?;
    if let Some(protocol_uri) = startup_args.protocol_uri() {
        handle_protocol_activation(protocol_uri.to_string());
    }
    let shell_result = crate::cli::run_shell();
    drop(listener);
    let diagnostics_result = crate::diagnostics::shutdown();
    match (shell_result, diagnostics_result) {
        (Ok(()), Ok(())) => Ok(()),
        (Err(error), Ok(())) => Err(error),
        (Ok(()), Err(error)) => Err(error),
        (Err(shell_error), Err(diagnostics_error)) => Err(format!(
            "{shell_error}; diagnostics shutdown also failed: {diagnostics_error}"
        )),
    }
}

fn handle_protocol_activation(protocol_uri: String) {
    match protocol::resolve_entry_preview(&protocol_uri) {
        Ok(preview) => {
            println!(
                "protocol_entry_ok display_name=\"{}\" server_url=\"{}\" claim_code=\"{}\" consume_url=\"{}\"",
                escape_log_value(&preview.display_name),
                escape_log_value(&preview.server_url),
                escape_log_value(&preview.claim_code),
                escape_log_value(&preview.consume_url)
            );
        }
        Err(error) => {
            println!(
                "protocol_entry_error reason=\"{}\" status={} entry=\"{}\"",
                error.reason(),
                error.status_code().unwrap_or_default(),
                escape_log_value(error.entry_url().unwrap_or("-"))
            );
        }
    }
    let _ = std::io::stdout().flush();
}

fn escape_log_value(value: &str) -> String {
    let mut escaped = String::with_capacity(value.len());
    for ch in value.chars() {
        match ch {
            '\\' => escaped.push_str("\\\\"),
            '"' => escaped.push_str("\\\""),
            '\n' => escaped.push_str("\\n"),
            '\r' => escaped.push_str("\\r"),
            '\t' => escaped.push_str("\\t"),
            other => escaped.push(other),
        }
    }
    escaped
}
