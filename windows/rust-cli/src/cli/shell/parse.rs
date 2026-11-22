use std::time::Duration;

use backend_rust::YUMEDISK_MAX_USABLE_TARGET_ID;

use crate::cli::host::AppResult;
use crate::cli::host::CreateLocalDiskRequest;
use crate::cli::host::CreateLocalDiskSource;
use crate::cli::host::RemoveSharedMemorySelector;
use crate::cli::host::RemoveTargetSelector;
use host_media::NetworkCacheDefaults;

const CACHE_CONFIG_USAGE: &str = "cc requires [fifo=<blocks>] [lru=<blocks>] [temps=<slots>] [tempio=<n>] [pre=<slots>] [block=<bytes>] [scan=<ms>] [ttl=<ms>]";
const NETWORK_CONFIG_USAGE: &str = "nc requires [compress=<true|false>]";
const AUTH_USAGE: &str = "auth requires <server_url> <claim_code> [target=<id>|<id>] [cache=<true|false>] [reconnect=<true|false>]";
const CREATE_MEMORY_TARGET_USAGE: &str = "mem requires size=<mib>|smid=<id> [ro=<true|false>] [read_split=<bytes>] [depth=<n>] [workers=<n>] [target=<id>]";
const CREATE_PROTOGENETIC_MEMORY_TARGET_USAGE: &str = "protomem requires size=<mib> [ro=<true|false>] [read_split=<bytes>] [depth=<n>] [workers=<n>] [target=<id>]";
const CREATE_FILE_TARGET_USAGE: &str = "file requires <path> [ro=<true|false>] [read_split=<bytes>] [depth=<n>] [workers=<n>] [target=<id>]";
const DENSE_MEMORY_WARNING_MIB: u64 = 1024;
const DENSE_MEMORY_WARNING: &str = "warning: dense memory disk larger than 1024 MiB may consume all system memory, degrade performance, or fail to create";

pub(super) fn dense_memory_warning(size_mib: u64) -> Option<&'static str> {
    (size_mib > DENSE_MEMORY_WARNING_MIB).then_some(DENSE_MEMORY_WARNING)
}

pub(super) enum RemoveCommand {
    Target(RemoveTargetSelector),
    SharedMemory(RemoveSharedMemorySelector),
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
    pub(super) reconnect_enabled: bool,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
struct CreateDiskOptions {
    read_only: bool,
    read_split_bytes: u32,
    queue_depth: Option<u32>,
    read_worker_count: Option<u16>,
    pub(super) target_id: Option<u32>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(super) struct DebugReadCommand {
    pub(super) target_id: u32,
    pub(super) offset: u64,
    pub(super) length: usize,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(super) struct DebugWriteCommand {
    pub(super) target_id: u32,
    pub(super) offset: u64,
    pub(super) bytes: Vec<u8>,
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

pub(super) fn parse_remove_args(args: &[&str]) -> AppResult<RemoveCommand> {
    if args.len() != 1 {
        return Err("rm requires target=<id>|target=all|smid=<id>|smid=all".to_string());
    }
    let Some(arg) = args.first().copied() else {
        return Err("rm requires target=<id>|target=all|smid=<id>|smid=all".to_string());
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
        "smid" => {
            if value.eq_ignore_ascii_case("all") {
                Ok(RemoveCommand::SharedMemory(RemoveSharedMemorySelector::All))
            } else {
                Ok(RemoveCommand::SharedMemory(
                    RemoveSharedMemorySelector::One(parse_u64_value(Some(value), "smid")?),
                ))
            }
        }
        _ => Err("rm requires target=<id>|target=all|smid=<id>|smid=all".to_string()),
    }
}

pub(super) fn parse_debug_read_args(args: &[&str]) -> AppResult<DebugReadCommand> {
    if args.len() != 3 {
        return Err("dbg-read requires target=<id> offset=<bytes> length=<bytes>".to_string());
    }
    let mut target_id = None;
    let mut offset = None;
    let mut length = None;
    for token in args {
        let (key, value) = split_key_value(token)?;
        match key {
            "target" => target_id = Some(parse_target_value(value)?),
            "offset" => offset = Some(parse_u64_value(Some(value), "offset")?),
            "length" => length = Some(parse_length_value(value)?),
            _ => {
                return Err(
                    "dbg-read requires target=<id> offset=<bytes> length=<bytes>".to_string(),
                );
            }
        }
    }
    Ok(DebugReadCommand {
        target_id: target_id.ok_or_else(|| {
            "dbg-read requires target=<id> offset=<bytes> length=<bytes>".to_string()
        })?,
        offset: offset.ok_or_else(|| {
            "dbg-read requires target=<id> offset=<bytes> length=<bytes>".to_string()
        })?,
        length: length.ok_or_else(|| {
            "dbg-read requires target=<id> offset=<bytes> length=<bytes>".to_string()
        })?,
    })
}

pub(super) fn parse_debug_write_args(args: &[&str]) -> AppResult<DebugWriteCommand> {
    if args.len() != 3 {
        return Err("dbg-write requires target=<id> offset=<bytes> hex=<...>".to_string());
    }
    let mut target_id = None;
    let mut offset = None;
    let mut bytes = None;
    for token in args {
        let (key, value) = split_key_value(token)?;
        match key {
            "target" => target_id = Some(parse_target_value(value)?),
            "offset" => offset = Some(parse_u64_value(Some(value), "offset")?),
            "hex" => bytes = Some(parse_hex_bytes(value)?),
            _ => return Err("dbg-write requires target=<id> offset=<bytes> hex=<...>".to_string()),
        }
    }
    Ok(DebugWriteCommand {
        target_id: target_id
            .ok_or_else(|| "dbg-write requires target=<id> offset=<bytes> hex=<...>".to_string())?,
        offset: offset
            .ok_or_else(|| "dbg-write requires target=<id> offset=<bytes> hex=<...>".to_string())?,
        bytes: bytes
            .ok_or_else(|| "dbg-write requires target=<id> offset=<bytes> hex=<...>".to_string())?,
    })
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
    let mut temps_seen = false;
    let mut tempio_seen = false;
    let mut pre_seen = false;
    let mut block_seen = false;
    let mut scan_seen = false;
    let mut ttl_seen = false;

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
            "temps" => {
                if temps_seen {
                    return Err("duplicate temps".to_string());
                }
                next.temp_slots = parse_nonzero_usize_value(value, "temps")?;
                temps_seen = true;
            }
            "tempio" => {
                if tempio_seen {
                    return Err("duplicate tempio".to_string());
                }
                next.temp_io_parallelism = parse_nonzero_usize_value(value, "tempio")?;
                tempio_seen = true;
            }
            "pre" => {
                if pre_seen {
                    return Err("duplicate pre".to_string());
                }
                next.pre_write_slots = parse_nonzero_usize_value(value, "pre")?;
                pre_seen = true;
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
                next.pre_write_ttl = parse_nonzero_duration_millis(value, "ttl")?;
                ttl_seen = true;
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
    let mut reconnect_enabled = false;
    let mut target_seen = false;
    let mut cache_seen = false;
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
        "smid" => CreateLocalDiskSource::SharedMemoryId(parse_u64_value(Some(value), "smid")?),
        _ => return Err(CREATE_MEMORY_TARGET_USAGE.to_string()),
    };
    let options = parse_create_disk_options(&args[1..], CREATE_MEMORY_TARGET_USAGE)?;

    Ok(CreateLocalDiskRequest {
        source,
        read_only: options.read_only,
        read_split_bytes: options.read_split_bytes,
        queue_depth: options.queue_depth,
        read_worker_count: options.read_worker_count,
        target_id: options.target_id,
    })
}

pub(super) fn parse_create_protogenetic_memory_disk_args(
    args: &[&str],
) -> AppResult<CreateLocalDiskRequest> {
    let Some(first) = args.first().copied() else {
        return Err(CREATE_PROTOGENETIC_MEMORY_TARGET_USAGE.to_string());
    };

    let (key, value) = split_key_value(first)?;
    if key != "size" {
        return Err(CREATE_PROTOGENETIC_MEMORY_TARGET_USAGE.to_string());
    }
    let source =
        CreateLocalDiskSource::ProtogeneticMemorySizeMib(parse_u64_value(Some(value), "size mib")?);
    let options = parse_create_disk_options(&args[1..], CREATE_PROTOGENETIC_MEMORY_TARGET_USAGE)?;

    Ok(CreateLocalDiskRequest {
        source,
        read_only: options.read_only,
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
    let options = parse_create_disk_options(&args[1..], CREATE_FILE_TARGET_USAGE)?;

    Ok(CreateLocalDiskRequest {
        source: CreateLocalDiskSource::FilePath(path.to_string()),
        read_only: options.read_only,
        read_split_bytes: options.read_split_bytes,
        queue_depth: options.queue_depth,
        read_worker_count: options.read_worker_count,
        target_id: options.target_id,
    })
}

fn parse_create_disk_options(args: &[&str], usage: &str) -> AppResult<CreateDiskOptions> {
    let mut read_only = false;
    let mut read_split_bytes = 0u32;
    let mut queue_depth = None;
    let mut read_worker_count = None;
    let mut target_id = None;
    let mut read_only_seen = false;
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

fn parse_length_value(value: &str) -> AppResult<usize> {
    let length = parse_u64_value(Some(value), "length")?;
    usize::try_from(length).map_err(|_| "length-too-large".to_string())
}

fn parse_hex_bytes(text: &str) -> AppResult<Vec<u8>> {
    let normalized = text
        .strip_prefix("0x")
        .or_else(|| text.strip_prefix("0X"))
        .unwrap_or(text)
        .bytes()
        .filter(|byte| !matches!(byte, b'-' | b'_' | b':'))
        .collect::<Vec<_>>();
    if normalized.is_empty() {
        return Err("hex must not be empty".to_string());
    }
    if normalized.len() % 2 != 0 {
        return Err("hex length must be even".to_string());
    }
    let mut bytes = Vec::with_capacity(normalized.len() / 2);
    for pair in normalized.chunks_exact(2) {
        let high = parse_hex_nibble(pair[0])?;
        let low = parse_hex_nibble(pair[1])?;
        bytes.push((high << 4) | low);
    }
    Ok(bytes)
}

fn parse_hex_nibble(value: u8) -> AppResult<u8> {
    match value {
        b'0'..=b'9' => Ok(value - b'0'),
        b'a'..=b'f' => Ok(value - b'a' + 10),
        b'A'..=b'F' => Ok(value - b'A' + 10),
        _ => Err(format!("invalid hex digit: {}", char::from(value))),
    }
}
