use std::time::Duration;

use crate::backend::AppResult;
use crate::backend::CreateLocalDiskRequest;
use crate::backend::CreateLocalDiskSource;
use crate::backend::RemoveDeviceSelector;
use host_media::CacheConfig;

pub(super) const CC_ARGS: &str = "[fifo=<blocks>] [lru=<blocks>] [flushio=<n>] [block=<bytes>] [scan=<ms>] [ttl=<ms>] [flushlimit=<bytes>] [flushbatch=<bytes>] [readahead=<bytes>] [bigread=<bytes>] [bigwrite=<bytes>]";
pub(super) const AUTH_ARGS: &str = "<server_url> <claim_code> [devid=<id>|<id>] [cache=<true|false>] [rocache=<true|false>] [reconnect=<true|false>]";
pub(super) const MEM_ARGS: &str = "size=<mib> [sparse=<true|false>] [ro=<true|false>] [page=<true|false>] [depth=<n>] [workers=<n>] [devid=<id>]";
pub(super) const FILE_ARGS: &str =
    "<path> [ro=<true|false>] [repair=<true|false>] [depth=<n>] [workers=<n>] [devid=<id>]";
pub(super) const RM_ARGS: &str = "devid=<id>|devid=all";
pub(super) const COMPACT_ARGS: &str = "devid=<id> <true|false>";
pub(super) const CAPTURE_USAGE: &str = "capture requires start|stop|status";
pub(super) const DIAG_USAGE: &str = "diag requires start|status|stop";

const DENSE_MEMORY_WARNING_MIB: u64 = 1024;
const DENSE_MEMORY_WARNING: &str = "warning: dense memory disk larger than 1024 MiB may consume all system memory, degrade performance, or fail to create";

pub(super) fn dense_memory_warning(size_mib: u64) -> Option<&'static str> {
    (size_mib > DENSE_MEMORY_WARNING_MIB).then_some(DENSE_MEMORY_WARNING)
}

pub(super) enum RemoveCommand {
    Device(RemoveDeviceSelector),
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(super) enum CacheConfigCommand {
    Show,
    Update(CacheConfig),
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(super) struct AuthCommand<'a> {
    pub(super) server_url: &'a str,
    pub(super) claim_code: &'a str,
    pub(super) device_id: Option<u32>,
    pub(super) cache_enabled: bool,
    pub(super) read_only_cache_enabled: bool,
    pub(super) reconnect_enabled: bool,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
struct CreateDiskOptions {
    read_only: bool,
    page_delivery: bool,
    sparse: bool,
    queue_depth: Option<u32>,
    read_worker_count: Option<u16>,
    pub(super) device_id: Option<u32>,
    repair: bool,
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
        _ => Err(DIAG_USAGE.to_string()),
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(super) enum CaptureCommand {
    Start { path: Option<String> },
    Stop,
    Status,
}

pub(super) fn parse_capture_args(args: &[&str]) -> AppResult<CaptureCommand> {
    let Some(command) = args.first() else {
        return Err(CAPTURE_USAGE.to_string());
    };
    match command.to_ascii_lowercase().as_str() {
        "start" => {
            let mut path = None;
            for arg in args.iter().skip(1) {
                let (key, value) = split_key_value(arg)?;
                if key != "path" {
                    return Err("capture start requires [path=<file>]".to_string());
                }
                if value.is_empty() {
                    return Err("capture start path must not be empty".to_string());
                }
                path = Some(value.to_string());
            }
            Ok(CaptureCommand::Start { path })
        }
        "stop" if args.len() == 1 => Ok(CaptureCommand::Stop),
        "status" if args.len() == 1 => Ok(CaptureCommand::Status),
        _ => Err(CAPTURE_USAGE.to_string()),
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(super) struct CompactCommand {
    pub(super) device_id: u32,
    pub(super) compression_enabled: bool,
}

pub(super) fn parse_compact_args(args: &[&str]) -> AppResult<CompactCommand> {
    if args.len() != 2 {
        return Err(format!("compact requires {COMPACT_ARGS}"));
    }
    let (key, value) = split_key_value(args[0])?;
    if key != "devid" {
        return Err(format!("compact requires {COMPACT_ARGS}"));
    }
    if value.eq_ignore_ascii_case("all") {
        return Err("compact requires a single devid; devid=all is not allowed".to_string());
    }
    let device_id = parse_device_id_value(value)?;
    let compression_enabled = parse_bool_value(args[1])?;
    Ok(CompactCommand {
        device_id,
        compression_enabled,
    })
}

pub(super) fn parse_remove_args(args: &[&str]) -> AppResult<RemoveCommand> {
    if args.len() != 1 {
        return Err(format!("rm requires {RM_ARGS}"));
    }
    let Some(arg) = args.first().copied() else {
        return Err(format!("rm requires {RM_ARGS}"));
    };
    let (key, value) = split_key_value(arg)?;
    match key {
        "devid" => {
            if value.eq_ignore_ascii_case("all") {
                Ok(RemoveCommand::Device(RemoveDeviceSelector::All))
            } else {
                Ok(RemoveCommand::Device(RemoveDeviceSelector::One(
                    parse_device_id_value(value)?,
                )))
            }
        }
        _ => Err(format!("rm requires {RM_ARGS}")),
    }
}

pub(super) fn parse_cache_config_args(
    args: &[&str],
    current: CacheConfig,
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
                next.flush_pending_limit_bytes = parse_nonzero_usize_value(value, "flushlimit")?;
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
                next.dirty_scan_interval = parse_nonzero_duration_millis(value, "scan")?;
                scan_seen = true;
            }
            "ttl" => {
                if ttl_seen {
                    return Err("duplicate ttl".to_string());
                }
                next.flush_merge_ttl = parse_nonzero_duration_millis(value, "ttl")?;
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
            _ => return Err(format!("cc requires {CC_ARGS}")),
        }
    }

    /* 规范化规则只来自现有 host-media/cache 能力，CLI 不复制一份。 */
    Ok(CacheConfigCommand::Update(
        next.normalized().map_err(|error| error.to_string())?,
    ))
}

pub(super) fn parse_auth_args<'a>(args: &'a [&'a str]) -> AppResult<AuthCommand<'a>> {
    let Some(server_url) = args.first().copied() else {
        return Err(format!("auth requires {AUTH_ARGS}"));
    };
    let Some(claim_code) = args.get(1).copied() else {
        return Err(format!("auth requires {AUTH_ARGS}"));
    };

    let mut device_id = None;
    let mut cache_enabled = true;
    let mut read_only_cache_enabled = false;
    let mut reconnect_enabled = false;
    let mut device_id_seen = false;
    let mut cache_seen = false;
    let mut read_only_cache_seen = false;
    let mut reconnect_seen = false;
    for token in args.iter().skip(2).copied() {
        if let Ok((key, value)) = split_key_value(token) {
            match key {
                "devid" => {
                    if device_id_seen {
                        return Err("duplicate devid".to_string());
                    }
                    device_id = Some(parse_device_id_value(value)?);
                    device_id_seen = true;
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
                _ => return Err(format!("auth requires {AUTH_ARGS}")),
            }
            continue;
        }

        if device_id_seen {
            return Err(format!("auth requires {AUTH_ARGS}"));
        }
        device_id = Some(parse_device_id_value(token)?);
        device_id_seen = true;
    }

    Ok(AuthCommand {
        server_url,
        claim_code,
        device_id,
        cache_enabled,
        read_only_cache_enabled,
        reconnect_enabled,
    })
}

pub(super) fn parse_create_memory_disk_args(args: &[&str]) -> AppResult<CreateLocalDiskRequest> {
    let Some(first) = args.first().copied() else {
        return Err(format!("mem requires {MEM_ARGS}"));
    };

    let (key, value) = split_key_value(first)?;
    let source = match key {
        "size" => CreateLocalDiskSource::SizeMib(parse_u64_value(Some(value), "size mib")?),
        _ => return Err(format!("mem requires {MEM_ARGS}")),
    };
    let options = parse_create_disk_options(
        &args[1..],
        format!("mem requires {MEM_ARGS}"),
        true,
        true,
        false,
    )?;

    Ok(CreateLocalDiskRequest {
        source,
        read_only: options.read_only,
        page_delivery: options.page_delivery,
        sparse: options.sparse,
        queue_depth: options.queue_depth,
        read_worker_count: options.read_worker_count,
        device_id: options.device_id,
        repair: false,
    })
}

pub(super) fn parse_create_file_disk_args(args: &[&str]) -> AppResult<CreateLocalDiskRequest> {
    let Some(path) = args.first().copied() else {
        return Err(format!("file requires {FILE_ARGS}"));
    };
    let options = parse_create_disk_options(
        &args[1..],
        format!("file requires {FILE_ARGS}"),
        false,
        false,
        true,
    )?;

    Ok(CreateLocalDiskRequest {
        source: CreateLocalDiskSource::FilePath(path.to_string()),
        read_only: options.read_only,
        page_delivery: options.page_delivery,
        sparse: false,
        queue_depth: options.queue_depth,
        read_worker_count: options.read_worker_count,
        device_id: options.device_id,
        repair: options.repair,
    })
}

fn parse_create_disk_options(
    args: &[&str],
    usage: String,
    page_delivery_allowed: bool,
    sparse_allowed: bool,
    repair_allowed: bool,
) -> AppResult<CreateDiskOptions> {
    let mut read_only = false;
    let mut page_delivery = true;
    let mut sparse = false;
    let mut queue_depth = None;
    let mut read_worker_count = None;
    let mut device_id = None;
    let mut read_only_seen = false;
    let mut page_seen = false;
    let mut sparse_seen = false;
    let mut depth_seen = false;
    let mut workers_seen = false;
    let mut device_id_seen = false;
    let mut repair = false;
    let mut repair_seen = false;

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
            "devid" => {
                if device_id_seen {
                    return Err("duplicate devid".to_string());
                }
                device_id = Some(parse_device_id_value(value)?);
                device_id_seen = true;
            }
            "repair" if repair_allowed => {
                if repair_seen {
                    return Err("duplicate repair".to_string());
                }
                repair = parse_bool_value(value)?;
                repair_seen = true;
            }
            _ => return Err(usage),
        }
    }

    Ok(CreateDiskOptions {
        read_only,
        page_delivery,
        sparse,
        queue_depth,
        read_worker_count,
        device_id,
        repair,
    })
}

pub(super) use crate::backend::tokenize_command_line;

fn parse_device_id_value(text: &str) -> AppResult<u32> {
    parse_u32_value(text, "devid")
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
