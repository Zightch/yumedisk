use backend_rust::YUMEDISK_MAX_USABLE_TARGET_ID;

use crate::cli::host::AppResult;

use super::StagingDisposition;
use super::TestCommand;
use super::TestConfig;
use super::TestKind;

const TEST_USAGE: &str =
    "test requires <subcommand>|stop|status|list; use test list for subcommands";
const MIB_BYTES: u64 = 1024 * 1024;
const MAX_THREADS: usize = 128;
const MAX_HOLD_DISKS: usize = 64;
const MAX_NAME_PREFIX_CHARS: usize = 96;
const MAX_DELAY_MS: u64 = 3_600_000;

pub(crate) fn parse_test_command(args: &[&str]) -> AppResult<TestCommand> {
    let Some(command) = args.first().copied() else {
        return Err(TEST_USAGE.to_string());
    };
    let command_lower = command.to_ascii_lowercase();
    match command_lower.as_str() {
        "stop" if args.len() == 1 => Ok(TestCommand::Stop),
        "status" if args.len() == 1 => Ok(TestCommand::Status),
        "list" if args.len() == 1 => Ok(TestCommand::List),
        "pause-renegotiate" | "network-reconnect" => Err(format!(
            "test {command_lower} requires a server environment and is not supported by rust-cli yet"
        )),
        _ => {
            let kind = TestKind::from_command(&command_lower)
                .ok_or_else(|| format!("unknown test subcommand: {command}; use test list"))?;
            let mut config = TestConfig::defaults(kind);
            for token in &args[1..] {
                parse_parameter(&mut config, token)?;
            }
            validate(&config)?;
            Ok(TestCommand::Run(config))
        }
    }
}

fn parse_parameter(config: &mut TestConfig, token: &str) -> AppResult<()> {
    let Some((key, value)) = token.split_once('=') else {
        return Err(format!("invalid argument: {token}"));
    };
    if !key_allowed(config.kind, key) {
        return Err(format!(
            "test {} does not accept parameter {key}",
            config.kind.command_name()
        ));
    }
    match key {
        "threads" => {
            let threads = parse_usize(value, "threads")?;
            if threads == 0 || threads > MAX_THREADS {
                return Err(format!("threads must be in 1..={MAX_THREADS}"));
            }
            config.threads = threads;
        }
        "rounds" => config.rounds = parse_u64(value, "rounds")?,
        "delay_ms" => {
            let delay_ms = parse_u64(value, "delay_ms")?;
            if delay_ms > MAX_DELAY_MS {
                return Err(format!("delay_ms must be <= {MAX_DELAY_MS}"));
            }
            config.delay_ms = delay_ms;
        }
        "size" => {
            let size_mib = parse_u64(value, "size")?;
            if size_mib == 0 {
                return Err("size must be greater than 0 MiB".to_string());
            }
            config.size_bytes = size_mib
                .checked_mul(MIB_BYTES)
                .ok_or_else(|| format!("size too large: {value} MiB"))?;
        }
        "disposition" => {
            config.disposition = match value {
                "adopt" => StagingDisposition::Adopt,
                "discard" => StagingDisposition::Discard,
                other => return Err(format!("invalid disposition: {other} (adopt|discard)")),
            };
        }
        "target" => {
            let target = value
                .parse::<u32>()
                .map_err(|_| format!("invalid target: {value}"))?;
            if target > YUMEDISK_MAX_USABLE_TARGET_ID {
                return Err(format!("target out of range: {value}"));
            }
            config.target = Some(target);
        }
        "disks" => {
            let disks = parse_usize(value, "disks")?;
            if disks == 0 || disks > MAX_HOLD_DISKS {
                return Err(format!("disks must be in 1..={MAX_HOLD_DISKS}"));
            }
            config.disks = disks;
        }
        "name_prefix" => {
            if value.is_empty() {
                return Err("name_prefix must not be empty".to_string());
            }
            if value.chars().count() > MAX_NAME_PREFIX_CHARS {
                return Err(format!(
                    "name_prefix must be at most {MAX_NAME_PREFIX_CHARS} characters"
                ));
            }
            config.name_prefix = value.to_string();
        }
        "stall_ms" => {
            let stall_ms = parse_u64(value, "stall_ms")?;
            if stall_ms == 0 {
                return Err("stall_ms must be greater than 0".to_string());
            }
            config.stall_ms = stall_ms;
        }
        "abort_on_stall" => config.abort_on_stall = parse_bool(value)?,
        _ => unreachable!("key_allowed and parse_parameter must stay in sync"),
    }
    Ok(())
}

fn key_allowed(kind: TestKind, key: &str) -> bool {
    match key {
        "rounds" | "size" | "stall_ms" | "abort_on_stall" => true,
        "threads" => matches!(
            kind,
            TestKind::ConcurrencyAddRemove
                | TestKind::CreateRace
                | TestKind::RemoveRace
                | TestKind::CloseRemoveRace
        ),
        "delay_ms" | "disposition" => kind == TestKind::ConcurrencyAddRemove,
        "target" => matches!(kind, TestKind::CreateRace | TestKind::TargetReuse200),
        "disks" | "name_prefix" => kind == TestKind::Hold,
        _ => false,
    }
}

fn validate(config: &TestConfig) -> AppResult<()> {
    if config.kind == TestKind::CloseRemoveRace && config.threads != 2 {
        return Err("close-remove-race requires threads=2".to_string());
    }
    Ok(())
}

fn parse_usize(text: &str, name: &str) -> AppResult<usize> {
    text.parse::<usize>()
        .map_err(|_| format!("invalid {name}: {text}"))
}

fn parse_u64(text: &str, name: &str) -> AppResult<u64> {
    text.parse::<u64>()
        .map_err(|_| format!("invalid {name}: {text}"))
}

fn parse_bool(text: &str) -> AppResult<bool> {
    match text {
        "true" | "1" => Ok(true),
        "false" | "0" => Ok(false),
        other => Err(format!("invalid bool: {other}")),
    }
}
