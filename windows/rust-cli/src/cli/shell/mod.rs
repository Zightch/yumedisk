use std::io;
use std::io::Write;
use std::sync::Arc;
use std::sync::Mutex;

use network_core::config::NetworkRuntimeConfig;

use super::host::AppResult;
use super::host::CliHost;
use super::host::CreateLocalDiskSource;

mod output;
mod parse;
mod reap;

use self::output::bool_to_text;
use self::output::encode_hex;
use self::output::print_cache_config;
use self::output::print_debug;
use self::output::print_managed_disks;
use self::output::print_network_config;
use self::output::print_runtime_help;
use self::output::print_stats;
use self::parse::CacheConfigCommand;
use self::parse::DiagnosticCommand;
use self::parse::NetworkConfigCommand;
use self::parse::RemoveCommand;
use self::parse::dense_memory_warning;
use self::parse::parse_auth_args;
use self::parse::parse_cache_config_args;
use self::parse::parse_create_file_disk_args;
use self::parse::parse_create_memory_disk_args;
use self::parse::parse_create_protogenetic_memory_disk_args;
use self::parse::parse_debug_read_args;
use self::parse::parse_debug_write_args;
use self::parse::parse_diagnostic_command;
use self::parse::parse_network_config_args;
use self::parse::parse_remove_args;
use self::parse::parse_u64_value;
use self::parse::tokenize_command_line;
use self::reap::reap_dead_network_disks;
use self::reap::reap_host_disk_events;
use self::reap::reap_host_responses;
use self::reap::reap_host_session_notices;
use self::reap::reap_network_data_changed;
use self::reap::start_dead_network_reaper;
use self::reap::stop_dead_network_reaper;

enum LoopControl {
    Continue,
    Exit,
}

pub fn run_shell() -> AppResult<()> {
    let host = match CliHost::open() {
        Ok(host) => Arc::new(Mutex::new(host)),
        Err(error) => {
            return combine_shutdown_results(Err(error), crate::diagnostics::shutdown());
        }
    };
    let reaper = start_dead_network_reaper(Arc::clone(&host));
    println!("state=ready(rust-cli)");
    println!(
        "{}",
        host.lock()
            .expect("host poisoned")
            .query_session_state_text()
    );
    print_runtime_help();

    let loop_result = run_command_loop(&host);
    stop_dead_network_reaper(reaper);
    // The final diagnostic snapshot must run while BackendRust and every
    // network/cache snapshot registration are still alive. CliHost::shutdown
    // tears those resources down, so diagnostics intentionally finish first.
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
        reap_host_disk_events(host);
        reap_host_responses(host);
        reap_host_session_notices(host);
        reap_network_data_changed(host);
        reap_dead_network_disks(host);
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
            Ok(LoopControl::Continue) => {
                reap_host_disk_events(host);
                reap_host_responses(host);
                reap_host_session_notices(host);
                reap_network_data_changed(host);
                reap_dead_network_disks(host);
            }
            Ok(LoopControl::Exit) => {
                return Ok(());
            }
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
        "query" => {
            println!("{}", host.query_session_state_text());
            print_stats(host)?;
            Ok(LoopControl::Continue)
        }
        "stats" => {
            print_stats(host)?;
            Ok(LoopControl::Continue)
        }
        "ls" => {
            print_managed_disks(host);
            Ok(LoopControl::Continue)
        }
        "debug" => {
            print_debug(host)?;
            Ok(LoopControl::Continue)
        }
        "dbg-read" => {
            let request = parse_debug_read_args(args)?;
            let bytes =
                host.debug_read_target_bytes(request.target_id, request.offset, request.length)?;
            println!(
                "dbg-read target={}, offset={}, length={}, hex={}",
                request.target_id,
                request.offset,
                bytes.len(),
                encode_hex(&bytes)
            );
            Ok(LoopControl::Continue)
        }
        "dbg-write" => {
            let request = parse_debug_write_args(args)?;
            host.debug_write_target_bytes(request.target_id, request.offset, &request.bytes)?;
            println!(
                "dbg-write target={}, offset={}, length={}",
                request.target_id,
                request.offset,
                request.bytes.len()
            );
            Ok(LoopControl::Continue)
        }
        "sm" => {
            if args.len() != 1 {
                return Err("sm requires <size-mib>".to_string());
            }
            let size_mib = parse_u64_value(args.first().copied(), "size mib")?;
            if let Some(warning) = dense_memory_warning(size_mib) {
                eprintln!("{warning}");
            }
            let result = host.create_shared_memory(size_mib)?;
            println!(
                "created smid={}, size_bytes={}",
                result.smid, result.size_bytes
            );
            Ok(LoopControl::Continue)
        }
        "mem" => {
            let request = parse_create_memory_disk_args(args)?;
            if let CreateLocalDiskSource::SizeMib(size_mib) = &request.source {
                if let Some(warning) = dense_memory_warning(*size_mib) {
                    eprintln!("{warning}");
                }
            }
            let target_id = host.create_local_disk(request)?;
            println!("created target={}", target_id);
            Ok(LoopControl::Continue)
        }
        "protomem" => {
            let request = parse_create_protogenetic_memory_disk_args(args)?;
            if let CreateLocalDiskSource::ProtogeneticMemorySizeMib(size_mib) = &request.source {
                if let Some(warning) = dense_memory_warning(*size_mib) {
                    eprintln!("{warning}");
                }
            }
            let target_id = host.create_local_disk(request)?;
            println!("created target={}", target_id);
            Ok(LoopControl::Continue)
        }
        "file" => {
            let request = parse_create_file_disk_args(args)?;
            let target_id = host.create_local_disk(request)?;
            println!("created target={}", target_id);
            Ok(LoopControl::Continue)
        }
        "auth" => {
            let auth = parse_auth_args(args)?;
            let result = host.mount_network_disk(
                auth.server_url,
                auth.claim_code,
                auth.target_id,
                auth.cache_enabled,
                auth.reconnect_enabled,
            )?;
            println!(
                "mounted target={}, server_url={}, disk_id={}, session_id={}, disk_bytes={}, read_only={}, cache_enabled={}, reconnect_enabled={}, raw_limit_bytes={}",
                result.target_id,
                result.server_url,
                result.disk_id,
                result.session_id,
                result.disk_size_bytes,
                bool_to_text(result.read_only),
                bool_to_text(result.cache_enabled),
                bool_to_text(result.reconnect_enabled),
                network_core::protocol::MAX_DATA_PLANE_RAW_BYTES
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
        "nc" => {
            let command = parse_network_config_args(args)?;
            match command {
                NetworkConfigCommand::Show => {
                    print_network_config("network_config", host.network_runtime_config());
                }
                NetworkConfigCommand::Update(update) => {
                    if let Some(compression_enabled) = update.compression_enabled {
                        host.set_network_runtime_config(NetworkRuntimeConfig {
                            compression_enabled,
                        });
                        host.renegotiate_network_compression(compression_enabled)
                            .map_err(|error| error.to_string())?;
                    }
                    print_network_config("network_config_updated", host.network_runtime_config());
                }
            }
            Ok(LoopControl::Continue)
        }
        "rm" => {
            let selector = parse_remove_args(args)?;
            match selector {
                RemoveCommand::Target(target_selector) => {
                    let removed = host.remove_targets(target_selector)?;
                    println!("removed_targets={}", removed.len());
                }
                RemoveCommand::SharedMemory(smid_selector) => {
                    let removed = host.remove_shared_memory(smid_selector)?;
                    println!("removed_smid={}", removed.len());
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
