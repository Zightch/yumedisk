use std::io;
use std::io::Write;
use std::sync::Arc;
use std::sync::Mutex;

use network_core::config::NetworkRuntimeConfig;

use super::host::AppResult;
use super::host::CliHost;
use super::host::CreateLocalDiskSource;
use super::test::TestCommand;
use super::test::TestManager;
use super::test::list_lines;
use super::test::parse_test_command;

mod output;
mod parse;
mod reap;

use self::output::bool_to_text;
use self::output::print_cache_config;
use self::output::print_capture_status;
use self::output::print_debug;
use self::output::print_managed_disks;
use self::output::print_network_config;
use self::output::print_runtime_help;
use self::output::print_stats;
use self::parse::dense_memory_warning;
use self::parse::parse_auth_args;
use self::parse::parse_cache_config_args;
use self::parse::parse_create_file_disk_args;
use self::parse::parse_create_memory_disk_args;
use self::parse::parse_debug_args;
use self::parse::parse_diagnostic_command;
use self::parse::parse_network_config_args;
use self::parse::parse_remove_args;
use self::parse::tokenize_command_line;
use self::parse::CacheConfigCommand;
use self::parse::CaptureCommand;
use self::parse::DebugCommand;
use self::parse::DiagnosticCommand;
use self::parse::NetworkConfigCommand;
use self::parse::RemoveCommand;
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
    let tests = TestManager::new();
    println!("state=ready(rust-cli)");
    println!(
        "{}",
        host.lock()
            .expect("host poisoned")
            .query_session_state_text()
    );
    print_runtime_help();

    let loop_result = run_command_loop(&host, &tests);
    stop_dead_network_reaper(reaper);
    // Stop test threads before diagnostics and BackendRust are torn down; test
    // threads hold a shared Arc<BackendContext> and never take the host lock.
    tests.shutdown();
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

fn run_command_loop(host: &Arc<Mutex<CliHost>>, tests: &TestManager) -> AppResult<()> {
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

        match dispatch_command(host, tests, token_refs[0], &token_refs[1..]) {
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
    tests: &TestManager,
    command: &str,
    args: &[&str],
) -> AppResult<LoopControl> {
    if command.eq_ignore_ascii_case("diag") {
        return execute_diagnostic_command(args);
    }
    if command.eq_ignore_ascii_case("test") {
        return execute_test_command(host, tests, args);
    }
    if tests.owns_backend() && command_owns_backend(command) {
        return Err(format!(
            "{command} is rejected while a test owns the backend; use test stop first"
        ));
    }
    let mut host = host.lock().expect("host poisoned");
    execute_command(&mut host, command, args)
}

fn command_owns_backend(command: &str) -> bool {
    matches!(
        command.to_ascii_lowercase().as_str(),
        "mem" | "file" | "auth" | "rm"
    )
}

fn execute_test_command(
    host: &Arc<Mutex<CliHost>>,
    tests: &TestManager,
    args: &[&str],
) -> AppResult<LoopControl> {
    match parse_test_command(args)? {
        TestCommand::Run(config) => {
            // Clone the Arc while briefly holding the host lock. Test threads
            // call the backend directly and never take this lock again.
            let host_guard = host.lock().expect("host poisoned");
            let disks = host_guard.snapshot_managed_disks();
            if config.requires_empty_backend() {
                if !disks.is_empty() {
                    return Err(format!(
                        "test {} requires an empty backend; remove the managed disk(s) first",
                        config.kind.command_name()
                    ));
                }
                if host_guard.network_mount_count() != 0 {
                    return Err(format!(
                        "test {} requires no mounted network disks; unmount them first",
                        config.kind.command_name()
                    ));
                }
            }
            if let Some(device_id) = config.requires_free_device_id() {
                if disks.iter().any(|disk| disk.device_id == device_id) {
                    return Err(format!(
                        "test {} requires devid {} to be free; it is already in use",
                        config.kind.command_name(),
                        device_id
                    ));
                }
            }
            let context = host_guard.backend_context();
            drop(host_guard);
            tests.start(config, context)?;
        }
        TestCommand::Stop => tests.stop()?,
        TestCommand::Status => tests.status()?,
        TestCommand::List => {
            for line in list_lines() {
                println!("{line}");
            }
        }
    }
    Ok(LoopControl::Continue)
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
            match parse_debug_args(args)? {
                DebugCommand::Snapshot => print_debug(host)?,
                DebugCommand::Capture(CaptureCommand::Start { path }) => {
                    let status = host.start_disk_capture(path.as_deref())?;
                    print_capture_status("capture_started", &status);
                }
                DebugCommand::Capture(CaptureCommand::Stop) => {
                    let status = host.stop_disk_capture();
                    print_capture_status("capture_stopped", &status);
                }
                DebugCommand::Capture(CaptureCommand::Status) => {
                    let status = host.disk_capture_status();
                    print_capture_status("capture_status", &status);
                }
            }
            Ok(LoopControl::Continue)
        }
        "mem" => {
            let request = parse_create_memory_disk_args(args)?;
            if let CreateLocalDiskSource::SizeMib(size_mib) = &request.source {
                if !request.sparse {
                    if let Some(warning) = dense_memory_warning(*size_mib) {
                        eprintln!("{warning}");
                    }
                }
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
                RemoveCommand::Device(device_selector) => {
                    let removed = host.remove_devices(device_selector)?;
                    println!("removed_devids={}", removed.len());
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
