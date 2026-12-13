use std::time::Duration;

use backend_rust::YUMEDISK_MAX_USABLE_TARGET_ID;

use crate::cli::host::AppResult;
use crate::cli::host::CreateLocalDiskRequest;
use crate::cli::host::CreateLocalDiskSource;
use crate::cli::host::RemoveTargetSelector;
use host_media::NetworkCacheDefaults;

const CACHE_CONFIG_USAGE: &str = "cc requires [fifo=<blocks>] [lru=<blocks>] [flushio=<n>] [block=<bytes>] [scan=<ms>] [ttl=<ms>] [flushlimit=<bytes>] [flushbatch=<bytes>] [readahead=<bytes>] [bigread=<bytes>] [bigwrite=<bytes>]";

/* cache 的 normalize_config 会把小于 100ms 的值抬到 100ms；CLI 在解析时
   就按生效值保存，避免 `scan=20` 显示 20、实际跑 100。 */
const MIN_CACHE_INTERVAL: Duration = Duration::from_millis(100);

fn clamp_cache_interval(value: Duration) -> Duration {
    if value < MIN_CACHE_INTERVAL {
        MIN_CACHE_INTERVAL
    } else {
        value
    }
}
const NETWORK_CONFIG_USAGE: &str = "nc requires [compress=<true|false>]";
const AUTH_USAGE: &str = "auth requires <server_url> <claim_code> [target=<id>|<id>] [cache=<true|false>] [rocache=<true|false>] [reconnect=<true|false>]";
const CREATE_MEMORY_TARGET_USAGE: &str = "mem requires size=<mib> [sparse=<true|false>] [ro=<true|false>] [page=<true|false>] [read_split=<bytes>] [depth=<n>] [workers=<n>] [target=<id>]";
const CREATE_FILE_TARGET_USAGE: &str = "file requires <path> [ro=<true|false>] [read_split=<bytes>] [depth=<n>] [workers=<n>] [target=<id>]";
const DENSE_MEMORY_WARNING_MIB: u64 = 1024;
const DENSE_MEMORY_WARNING: &str = "warning: dense memory disk larger than 1024 MiB may consume all system memory, degrade performance, or fail to create";

pub(super) fn dense_memory_warning(size_mib: u64) -> Option<&'static str> {
    (size_mib > DENSE_MEMORY_WARNING_MIB).then_some(DENSE_MEMORY_WARNING)
}

pub(super) enum RemoveCommand {
    Target(RemoveTargetSelector),
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(super) enum CacheConfigCommand {
    Show,
    Update(NetworkCacheDefaults),
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(super) enum NetworkConfigCommand {
    Show,
    Update(NetworkConfigUpdate),
}

#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub(super) struct NetworkConfigUpdate {
    pub(super) compression_enabled: Option<bool>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(super) struct AuthCommand<'a> {
    pub(super) server_url: &'a str,
    pub(super) claim_code: &'a str,
    pub(super) target_id: Option<u32>,
    pub(super) cache_enabled: bool,
    pub(super) read_only_cache_enabled: bool,
    pub(super) reconnect_enabled: bool,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
struct CreateDiskOptions {
    read_only: bool,
    page_delivery: bool,
    sparse: bool,
    read_split_bytes: u32,
    queue_depth: Option<u32>,
    read_worker_count: Option<u16>,
    pub(super) target_id: Option<u32>,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(super) enum DiagnosticCommand {
    Start,
    Status,
    Stop,
}

pub(super) fn parse_diagnostic_command(args: &[&str]) -> AppResult<DiagnosticCommand> {
    match args {
        [command] if command.eq_ignore_ascii_case("start") => Ok(DiagnosticCommand::Start),
        [command] if command.eq_ignore_ascii_case("status") => Ok(DiagnosticCommand::Status),
        [command] if command.eq_ignore_ascii_case("stop") => Ok(DiagnosticCommand::Stop),
        _ => Err("diag requires start|status|stop".to_string()),
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(super) enum CaptureCommand {
    Start { path: Option<String> },
    Stop,
    Status,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(super) enum DebugCommand {
    Snapshot,
    Capture(CaptureCommand),
}

pub(super) fn parse_debug_args(args: &[&str]) -> AppResult<DebugCommand> {
    let Some(first) = args.first() else {
        return Ok(DebugCommand::Snapshot);
    };
    if !first.eq_ignore_ascii_case("capture") {
        return Err("debug requires no argument or capture start|stop|status".to_string());
    }
    Ok(DebugCommand::Capture(parse_capture_args(&args[1..])?))
}

pub(super) fn parse_capture_args(args: &[&str]) -> AppResult<CaptureCommand> {
    let Some(command) = args.first() else {
        return Err("debug capture requires start|stop|status".to_string());
    };
    match command.to_ascii_lowercase().as_str() {
        "start" => {
            let mut path = None;
            for arg in args.iter().skip(1) {
                let (key, value) = split_key_value(arg)?;
                if key != "path" {
                    return Err("debug capture start requires [path=<file>]".to_string());
                }
                if value.is_empty() {
                    return Err("debug capture start path must not be empty".to_string());
                }
                path = Some(value.to_string());
            }
            Ok(CaptureCommand::Start { path })
        }
        "stop" if args.len() == 1 => Ok(CaptureCommand::Stop),
        "status" if args.len() == 1 => Ok(CaptureCommand::Status),
        _ => Err("debug capture requires start|stop|status".to_string()),
    }
}

pub(super) fn parse_remove_args(args: &[&str]) -> AppResult<RemoveCommand> {
    if args.len() != 1 {
        return Err("rm requires target=<id>|target=all".to_string());
    }
    let Some(arg) = args.first().copied() else {
        return Err("rm requires target=<id>|target=all".to_string());
    };
    let (key, value) = split_key_value(arg)?;
    match key {
        "target" => {
            if value.eq_ignore_ascii_case("all") {
                Ok(RemoveCommand::Target(RemoveTargetSelector::All))
            } else {
                Ok(RemoveCommand::Target(RemoveTargetSelector::One(
                    parse_target_value(value)?,
                )))
            }
        }
        _ => Err("rm requires target=<id>|target=all".to_string()),
    }
}

pub(super) fn parse_cache_config_args(
    args: &[&str],
    current: NetworkCacheDefaults,
) -> AppResult<CacheConfigCommand> {
    if args.is_empty() {
        return Ok(CacheConfigCommand::Show);
    }

    let mut next = current;
    let mut fifo_seen = false;
    let mut lru_seen = false;
    let mut flushio_seen = false;
    let mut flushlimit_seen = false;
    let mut flushbatch_seen = false;
    let mut block_seen = false;
    let mut scan_seen = false;
    let mut ttl_seen = false;
    let mut readahead_seen = false;
    let mut bigread_seen = false;
    let mut bigwrite_seen = false;

    for token in args {
        let (key, value) = split_key_value(token)?;
        match key {
            "fifo" => {
                if fifo_seen {
                    return Err("duplicate fifo".to_string());
                }
                next.fifo_capacity_blocks = parse_nonzero_usize_value(value, "fifo")?;
                fifo_seen = true;
            }
            "lru" => {
                if lru_seen {
                    return Err("duplicate lru".to_string());
                }
                next.lru_capacity_blocks = parse_nonzero_usize_value(value, "lru")?;
                lru_seen = true;
            }
            "flushio" => {
                if flushio_seen {
                    return Err("duplicate flushio".to_string());
                }
                next.flush_io_parallelism = parse_nonzero_usize_value(value, "flushio")?;
                flushio_seen = true;
            }
            "flushlimit" => {
                if flushlimit_seen {
                    return Err("duplicate flushlimit".to_string());
                }
                next.flush_pending_limit_bytes =
                    parse_nonzero_usize_value(value, "flushlimit")?;
                flushlimit_seen = true;
            }
            "flushbatch" => {
                if flushbatch_seen {
                    return Err("duplicate flushbatch".to_string());
                }
                next.flush_batch_max_bytes = parse_nonzero_usize_value(value, "flushbatch")?;
                flushbatch_seen = true;
            }
            "block" => {
                if block_seen {
                    return Err("duplicate block".to_string());
                }
                next.block_size_bytes = parse_nonzero_u32_value(value, "block")?;
                block_seen = true;
            }
            "scan" => {
                if scan_seen {
                    return Err("duplicate scan".to_string());
                }
                next.dirty_scan_interval =
                    clamp_cache_interval(parse_nonzero_duration_millis(value, "scan")?);
                scan_seen = true;
            }
            "ttl" => {
                if ttl_seen {
                    return Err("duplicate ttl".to_string());
                }
                next.flush_merge_ttl =
                    clamp_cache_interval(parse_nonzero_duration_millis(value, "ttl")?);
                ttl_seen = true;
            }
            "readahead" => {
                if readahead_seen {
                    return Err("duplicate readahead".to_string());
                }
                next.readahead_bytes = parse_u32_value(value, "readahead")?;
                readahead_seen = true;
            }
            "bigread" => {
                if bigread_seen {
                    return Err("duplicate bigread".to_string());
                }
                next.large_read_bypass_bytes = parse_u32_value(value, "bigread")?;
                bigread_seen = true;
            }
            "bigwrite" => {
                if bigwrite_seen {
                    return Err("duplicate bigwrite".to_string());
                }
                next.large_write_bypass_bytes = parse_u32_value(value, "bigwrite")?;
                bigwrite_seen = true;
            }
            _ => return Err(CACHE_CONFIG_USAGE.to_string()),
        }
    }

    Ok(CacheConfigCommand::Update(next))
}

pub(super) fn parse_network_config_args(args: &[&str]) -> AppResult<NetworkConfigCommand> {
    if args.is_empty() {
        return Ok(NetworkConfigCommand::Show);
    }
    if args.len() > 2 {
        return Err(NETWORK_CONFIG_USAGE.to_string());
    }

    let mut update = NetworkConfigUpdate::default();
    for arg in args {
        let (key, value) = split_key_value(arg)?;
        match key {
            "compress" if update.compression_enabled.is_none() => {
                update.compression_enabled = Some(parse_bool_value(value)?);
            }
            _ => return Err(NETWORK_CONFIG_USAGE.to_string()),
        }
    }
    Ok(NetworkConfigCommand::Update(update))
}

pub(super) fn parse_auth_args<'a>(args: &'a [&'a str]) -> AppResult<AuthCommand<'a>> {
    let Some(server_url) = args.first().copied() else {
        return Err(AUTH_USAGE.to_string());
    };
    let Some(claim_code) = args.get(1).copied() else {
        return Err(AUTH_USAGE.to_string());
    };

    let mut target_id = None;
    let mut cache_enabled = true;
    let mut read_only_cache_enabled = false;
    let mut reconnect_enabled = false;
    let mut target_seen = false;
    let mut cache_seen = false;
    let mut read_only_cache_seen = false;
    let mut reconnect_seen = false;
    for token in args.iter().skip(2).copied() {
        if let Ok((key, value)) = split_key_value(token) {
            match key {
                "target" => {
                    if target_seen {
                        return Err("duplicate target".to_string());
                    }
                    target_id = Some(parse_target_value(value)?);
                    target_seen = true;
                }
                "cache" => {
                    if cache_seen {
                        return Err("duplicate cache".to_string());
                    }
                    cache_enabled = parse_bool_value(value)?;
                    cache_seen = true;
                }
                "rocache" => {
                    if read_only_cache_seen {
                        return Err("duplicate rocache".to_string());
                    }
                    read_only_cache_enabled = parse_bool_value(value)?;
                    read_only_cache_seen = true;
                }
                "reconnect" => {
                    if reconnect_seen {
                        return Err("duplicate reconnect".to_string());
                    }
                    reconnect_enabled = parse_bool_value(value)?;
                    reconnect_seen = true;
                }
                _ => return Err(AUTH_USAGE.to_string()),
            }
            continue;
        }

        if target_seen {
            return Err(AUTH_USAGE.to_string());
        }
        target_id = Some(parse_target_value(token)?);
        target_seen = true;
    }

    Ok(AuthCommand {
        server_url,
        claim_code,
        target_id,
        cache_enabled,
        read_only_cache_enabled,
        reconnect_enabled,
    })
}

pub(super) fn parse_create_memory_disk_args(args: &[&str]) -> AppResult<CreateLocalDiskRequest> {
    let Some(first) = args.first().copied() else {
        return Err(CREATE_MEMORY_TARGET_USAGE.to_string());
    };

    let (key, value) = split_key_value(first)?;
    let source = match key {
        "size" => CreateLocalDiskSource::SizeMib(parse_u64_value(Some(value), "size mib")?),
        _ => return Err(CREATE_MEMORY_TARGET_USAGE.to_string()),
    };
    let options = parse_create_disk_options(&args[1..], CREATE_MEMORY_TARGET_USAGE, true, true)?;

    Ok(CreateLocalDiskRequest {
        source,
        read_only: options.read_only,
        page_delivery: options.page_delivery,
        sparse: options.sparse,
        read_split_bytes: options.read_split_bytes,
        queue_depth: options.queue_depth,
        read_worker_count: options.read_worker_count,
        target_id: options.target_id,
    })
}

pub(super) fn parse_create_file_disk_args(args: &[&str]) -> AppResult<CreateLocalDiskRequest> {
    let Some(path) = args.first().copied() else {
        return Err(CREATE_FILE_TARGET_USAGE.to_string());
    };
    let options = parse_create_disk_options(&args[1..], CREATE_FILE_TARGET_USAGE, false, false)?;

    Ok(CreateLocalDiskRequest {
        source: CreateLocalDiskSource::FilePath(path.to_string()),
        read_only: options.read_only,
        page_delivery: options.page_delivery,
        sparse: false,
        read_split_bytes: options.read_split_bytes,
        queue_depth: options.queue_depth,
        read_worker_count: options.read_worker_count,
        target_id: options.target_id,
    })
}

fn parse_create_disk_options(
    args: &[&str],
    usage: &str,
    page_delivery_allowed: bool,
    sparse_allowed: bool,
) -> AppResult<CreateDiskOptions> {
    let mut read_only = false;
    let mut page_delivery = true;
    let mut sparse = false;
    let mut read_split_bytes = 0u32;
    let mut queue_depth = None;
    let mut read_worker_count = None;
    let mut target_id = None;
    let mut read_only_seen = false;
    let mut page_seen = false;
    let mut sparse_seen = false;
    let mut read_split_seen = false;
    let mut depth_seen = false;
    let mut workers_seen = false;
    let mut target_seen = false;

    for token in args {
        let (key, value) = split_key_value(token)?;
        match key {
            "ro" => {
                if read_only_seen {
                    return Err("duplicate ro".to_string());
                }
                read_only = parse_bool_value(value)?;
                read_only_seen = true;
            }
            "sparse" if sparse_allowed => {
                if sparse_seen {
                    return Err("duplicate sparse".to_string());
                }
                sparse = parse_bool_value(value)?;
                sparse_seen = true;
            }
            "page" if page_delivery_allowed => {
                if page_seen {
                    return Err("duplicate page".to_string());
                }
                page_delivery = parse_bool_value(value)?;
                page_seen = true;
            }
            "read_split" => {
                if read_split_seen {
                    return Err("duplicate read_split".to_string());
                }
                read_split_bytes = parse_u32_value(value, "read_split")?;
                read_split_seen = true;
            }
            "depth" => {
                if depth_seen {
                    return Err("duplicate depth".to_string());
                }
                let depth = parse_u32_value(value, "depth")?;
                if depth == 0 {
                    return Err("depth must be >= 1".to_string());
                }
                queue_depth = Some(depth);
                depth_seen = true;
            }
            "workers" => {
                if workers_seen {
                    return Err("duplicate workers".to_string());
                }
                let workers = parse_u32_value(value, "workers")?;
                if workers == 0 || workers > u32::from(u16::MAX) {
                    return Err("workers must be in 1..=65535".to_string());
                }
                read_worker_count = Some(workers as u16);
                workers_seen = true;
            }
            "target" => {
                if target_seen {
                    return Err("duplicate target".to_string());
                }
                target_id = Some(parse_target_value(value)?);
                target_seen = true;
            }
            _ => return Err(usage.to_string()),
        }
    }

    Ok(CreateDiskOptions {
        read_only,
        page_delivery,
        sparse,
        read_split_bytes,
        queue_depth,
        read_worker_count,
        target_id,
    })
}

pub(super) fn tokenize_command_line(line: &str) -> AppResult<Vec<String>> {
    let mut tokens = Vec::new();
    let mut current = String::new();
    let mut quote = None;

    for ch in line.chars() {
        match quote {
            Some(delimiter) if ch == delimiter => {
                quote = None;
            }
            Some(_) => current.push(ch),
            None if ch == '"' || ch == '\'' => {
                quote = Some(ch);
            }
            None if ch.is_whitespace() => {
                if !current.is_empty() {
                    tokens.push(std::mem::take(&mut current));
                }
            }
            None => current.push(ch),
        }
    }

    if let Some(delimiter) = quote {
        return Err(format!("unterminated quote: {}", delimiter));
    }
    if !current.is_empty() {
        tokens.push(current);
    }
    Ok(tokens)
}

fn parse_target_value(text: &str) -> AppResult<u32> {
    let value = parse_u32_value(text, "target")?;
    if value > YUMEDISK_MAX_USABLE_TARGET_ID {
        return Err(format!("target out of range: {}", text));
    }
    Ok(value)
}

fn parse_u32_value(text: &str, name: &str) -> AppResult<u32> {
    text.parse::<u32>()
        .map_err(|_| format!("invalid {}: {}", name, text))
}

pub(super) fn parse_u64_value(text: Option<&str>, name: &str) -> AppResult<u64> {
    let Some(text) = text else {
        return Err(format!("missing {}", name));
    };
    text.parse::<u64>()
        .map_err(|_| format!("invalid {}: {}", name, text))
}

fn parse_usize_value(text: &str, name: &str) -> AppResult<usize> {
    let value = parse_u64_value(Some(text), name)?;
    usize::try_from(value).map_err(|_| format!("{} too large: {}", name, text))
}

fn parse_nonzero_usize_value(text: &str, name: &str) -> AppResult<usize> {
    let value = parse_usize_value(text, name)?;
    if value == 0 {
        return Err(format!("{} must be greater than 0", name));
    }
    Ok(value)
}

fn parse_nonzero_u32_value(text: &str, name: &str) -> AppResult<u32> {
    let value = parse_u64_value(Some(text), name)?;
    let value = u32::try_from(value).map_err(|_| format!("{} too large: {}", name, text))?;
    if value == 0 {
        return Err(format!("{} must be greater than 0", name));
    }
    Ok(value)
}

fn parse_nonzero_duration_millis(text: &str, name: &str) -> AppResult<Duration> {
    let millis = parse_u64_value(Some(text), name)?;
    if millis == 0 {
        return Err(format!("{} must be greater than 0", name));
    }
    Ok(Duration::from_millis(millis))
}

fn parse_bool_value(text: &str) -> AppResult<bool> {
    match text {
        "true" => Ok(true),
        "false" => Ok(false),
        other => Err(format!("invalid bool: {}", other)),
    }
}

fn split_key_value(text: &str) -> AppResult<(&str, &str)> {
    let Some((key, value)) = text.split_once('=') else {
        return Err(format!("invalid argument: {}", text));
    };
    Ok((key, value))
}
