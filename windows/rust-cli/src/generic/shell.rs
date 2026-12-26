use std::io;
use std::io::Write;
use std::sync::Arc;
use std::sync::Mutex;

use crate::backend::AppResult;
use crate::backend::CliHost;
use crate::backend::CreateLocalDiskSource;

mod output;
mod parse;
mod reap;

use self::output::bool_to_text;
use self::output::print_cache_config;
use self::output::print_capture_status;
use self::output::print_formats;
use self::output::print_managed_disks;
use self::output::print_runtime_help;
use self::output::print_stats;
use self::parse::CacheConfigCommand;
use self::parse::CaptureCommand;
use self::parse::DiagnosticCommand;
use self::parse::RemoveCommand;
use self::parse::dense_memory_warning;
use self::parse::parse_auth_args;
use self::parse::parse_cache_config_args;
use self::parse::parse_capture_args;
use self::parse::parse_compact_args;
use self::parse::parse_create_file_disk_args;
use self::parse::parse_create_memory_disk_args;
use self::parse::parse_diagnostic_command;
use self::parse::parse_remove_args;
use self::parse::tokenize_command_line;
use self::reap::start_dead_network_reaper;
use self::reap::stop_dead_network_reaper;

#[derive(Debug)]
enum LoopControl {
    Continue,
    Exit,
}

pub(super) fn run_shell(host: CliHost) -> AppResult<()> {
    println!("state=ready(rust-cli_generic)");
    println!("{}", host.session_state_text());
    let host = Arc::new(Mutex::new(host));
    let reaper = start_dead_network_reaper(Arc::clone(&host));
    print_runtime_help();

    let loop_result = run_command_loop(&host);
    stop_dead_network_reaper(reaper);
    /* The final diagnostic snapshot must run while BackendRust and every
    network/cache snapshot registration are still alive. CliHost::shutdown
    tears those resources down, so diagnostics intentionally finish first. */
    let diagnostics_result = crate::diagnostics::shutdown();
    host.lock().expect("host poisoned").shutdown();
    combine_shutdown_results(loop_result, diagnostics_result)
}

fn combine_shutdown_results(
    shell_result: AppResult<()>,
    diagnostics_result: Result<(), String>,
) -> AppResult<()> {
    match (shell_result, diagnostics_result) {
        (Ok(()), Ok(())) => Ok(()),
        (Err(error), Ok(())) => Err(error),
        (Ok(()), Err(error)) => Err(error),
        (Err(shell_error), Err(diagnostics_error)) => Err(format!(
            "{shell_error}; diagnostics shutdown also failed: {diagnostics_error}"
        )),
    }
}

fn run_command_loop(host: &Arc<Mutex<CliHost>>) -> AppResult<()> {
    let stdin = io::stdin();

    loop {
        print!("> ");
        io::stdout()
            .flush()
            .map_err(|error| format!("stdout-flush-failed: {}", error))?;

        let mut line = String::new();
        let read = stdin
            .read_line(&mut line)
            .map_err(|error| format!("stdin-read-failed: {}", error))?;
        if read == 0 {
            println!("state=eof");
            return Ok(());
        }

        let tokens = match tokenize_command_line(&line) {
            Ok(tokens) => tokens,
            Err(error) => {
                eprintln!("error: {}", error);
                continue;
            }
        };
        if tokens.is_empty() {
            continue;
        }
        let token_refs = tokens.iter().map(String::as_str).collect::<Vec<_>>();

        match dispatch_command(host, token_refs[0], &token_refs[1..]) {
            Ok(LoopControl::Continue) => {}
            Ok(LoopControl::Exit) => return Ok(()),
            Err(error) => eprintln!("error: {}", error),
        }
    }
}

fn dispatch_command(
    host: &Arc<Mutex<CliHost>>,
    command: &str,
    args: &[&str],
) -> AppResult<LoopControl> {
    if command.eq_ignore_ascii_case("diag") {
        return execute_diagnostic_command(args);
    }
    let mut host = host.lock().expect("host poisoned");
    execute_command(&mut host, command, args)
}

fn execute_diagnostic_command(args: &[&str]) -> AppResult<LoopControl> {
    let command = parse_diagnostic_command(args)?;
    let lines = match command {
        DiagnosticCommand::Start => crate::diagnostics::start()?,
        DiagnosticCommand::Status => crate::diagnostics::status()?,
        DiagnosticCommand::Stop => crate::diagnostics::stop()?,
    };
    for line in lines {
        println!("{line}");
    }
    Ok(LoopControl::Continue)
}

fn execute_command(host: &mut CliHost, command: &str, args: &[&str]) -> AppResult<LoopControl> {
    match command.to_ascii_lowercase().as_str() {
        "help" => {
            print_runtime_help();
            Ok(LoopControl::Continue)
        }
        "stats" => {
            print_stats(host)?;
            Ok(LoopControl::Continue)
        }
        "devls" => {
            print_managed_disks(host);
            Ok(LoopControl::Continue)
        }
        "fmtls" => {
            print_formats(host);
            Ok(LoopControl::Continue)
        }
        "mem" => {
            let request = parse_create_memory_disk_args(args)?;
            if let CreateLocalDiskSource::SizeMib(size_mib) = &request.source
                && !request.sparse
                && let Some(warning) = dense_memory_warning(*size_mib)
            {
                eprintln!("{warning}");
            }
            let device_id = host.create_local_disk(request)?;
            println!("created devid={}", device_id);
            Ok(LoopControl::Continue)
        }
        "file" => {
            let request = parse_create_file_disk_args(args)?;
            let device_id = host.create_local_disk(request)?;
            println!("created devid={}", device_id);
            Ok(LoopControl::Continue)
        }
        "auth" => {
            let auth = parse_auth_args(args)?;
            let result = host.mount_network_disk(
                auth.server_url,
                auth.claim_code,
                auth.device_id,
                auth.cache_enabled,
                auth.reconnect_enabled,
                auth.read_only_cache_enabled,
            )?;
            println!(
                "mounted devid={}, server_url={}, disk_id={}, session_id={}, disk_bytes={}, read_only={}, cache_enabled={}, reconnect_enabled={}, raw_limit_bytes={}",
                result.device_id,
                result.server_url,
                result.disk_id,
                result.session_id,
                result.disk_size_bytes,
                bool_to_text(result.read_only),
                bool_to_text(result.cache_enabled),
                bool_to_text(result.reconnect_enabled),
                network_core::MAX_DATA_PLANE_RAW_BYTES
            );
            Ok(LoopControl::Continue)
        }
        "cc" => {
            let command = parse_cache_config_args(args, host.network_cache_defaults())?;
            match command {
                CacheConfigCommand::Show => {
                    print_cache_config("cache_config", host.network_cache_defaults());
                }
                CacheConfigCommand::Update(defaults) => {
                    host.set_network_cache_defaults(defaults);
                    print_cache_config("cache_config_updated", defaults);
                }
            }
            Ok(LoopControl::Continue)
        }
        "compact" => {
            let command = parse_compact_args(args)?;
            let outcome =
                host.set_network_disk_compact(command.device_id, command.compression_enabled)?;
            println!(
                "compact devid={} compression_enabled={} refreshed={} compact_version={}",
                outcome.device_id,
                bool_to_text(outcome.compression_enabled),
                bool_to_text(outcome.refreshed),
                outcome
                    .compact_version
                    .map(|version| version.to_string())
                    .unwrap_or_else(|| "-".to_string())
            );
            Ok(LoopControl::Continue)
        }
        "rm" => {
            let selector = parse_remove_args(args)?;
            let reports = match selector {
                RemoveCommand::Device(device_selector) => host.remove_devices(device_selector),
            };
            let total = reports.len();
            let succeeded = reports.iter().filter(|report| report.succeeded()).count();
            for report in &reports {
                match &report.error {
                    Some(error) => {
                        println!("rm devid={} result=error error={}", report.device_id, error)
                    }
                    None => println!("rm devid={} result=ok", report.device_id),
                }
            }
            let failed = total - succeeded;
            println!("rm_summary total={total} succeeded={succeeded} failed={failed}");
            if failed > 0 {
                return Err(format!(
                    "rm failed: {failed} of {total} disk(s) could not be removed"
                ));
            }
            Ok(LoopControl::Continue)
        }
        "capture" => {
            match parse_capture_args(args)? {
                CaptureCommand::Start { path } => {
                    let status = host.start_disk_capture(path.as_deref())?;
                    print_capture_status("capture_started", &status);
                }
                CaptureCommand::Stop => {
                    let status = host.stop_disk_capture();
                    print_capture_status("capture_stopped", &status);
                }
                CaptureCommand::Status => {
                    let status = host.disk_capture_status();
                    print_capture_status("capture_status", &status);
                }
            }
            Ok(LoopControl::Continue)
        }
        "exit" | "quit" => Ok(LoopControl::Exit),
        other => Err(format!("unknown command: {}", other)),
    }
}

#[cfg(test)]
mod tests;
