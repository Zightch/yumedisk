use crate::backend::AppResult;
use crate::backend::CaptureStatus;
use crate::backend::CliHost;
use crate::backend::NetworkMountResult;
use backend_rust::DiskSnapshot;
use backend_rust::SessionStats;
use host_media::CacheConfig;
use img_host::FormatInfo;
use img_host::PluginLoadError;

use super::parse::AUTH_ARGS;
use super::parse::CC_ARGS;
use super::parse::COMPACT_ARGS;
use super::parse::FILE_ARGS;
use super::parse::MEM_ARGS;
use super::parse::RM_ARGS;

pub(super) fn print_capture_status(prefix: &str, status: &CaptureStatus) {
    println!(
        "{} active={}, path={}, records={}, payload_bytes={}, error={}",
        prefix,
        bool_to_text(status.active),
        status.path.as_deref().unwrap_or("-"),
        status.records,
        status.payload_bytes,
        status.error.as_deref().unwrap_or("-"),
    );
}

pub(super) fn print_cache_config(prefix: &str, defaults: CacheConfig) {
    println!(
        "{} fifo_blocks={}, lru_blocks={}, flushio={}, block_size_bytes={}, dirty_scan_ms={}, flush_ttl_ms={}, flush_pending_limit_bytes={}, flush_batch_max_bytes={}, readahead_bytes={}, bigread_bytes={}, bigwrite_bytes={}, future_mounts_only=true",
        prefix,
        defaults.fifo_capacity_blocks,
        defaults.lru_capacity_blocks,
        defaults.flush_io_parallelism,
        defaults.block_size_bytes,
        defaults.dirty_scan_interval.as_millis(),
        defaults.flush_merge_ttl.as_millis(),
        defaults.flush_pending_limit_bytes,
        defaults.flush_batch_max_bytes,
        defaults.readahead_bytes,
        defaults.large_read_bypass_bytes,
        defaults.large_write_bypass_bytes
    );
}

pub(super) fn print_stats(host: &CliHost) -> AppResult<()> {
    let session_state = host.session_state_text();
    let stats = host.query_backend_stats()?;
    let disks = host.snapshot_managed_disks();
    let mounts = host.network_mounts();
    for line in stats_lines(&session_state, &stats, &disks, &mounts) {
        println!("{line}");
    }
    Ok(())
}

/// `stats` 的完整输出：会话状态、BackendRust 聚合统计、所有托管磁盘和
/// 所有网络挂载快照。`devls` 仍是只列磁盘的轻量视图。
pub(super) fn stats_lines(
    session_state: &str,
    stats: &SessionStats,
    disks: &[DiskSnapshot],
    mounts: &[NetworkMountResult],
) -> Vec<String> {
    let mut lines = Vec::new();
    lines.push(format!("session_state {session_state}"));
    lines.push(format!(
        "backend_stats heartbeat_sent={}, command_failures={}, protocol_failures={}, responses_queued={}, responses_dropped={}, session_notices_queued={}, session_notices_dropped={}, disk_count={}",
        stats.heartbeat_sent,
        stats.command_failures,
        stats.protocol_failures,
        stats.responses_queued,
        stats.responses_dropped,
        stats.session_notices_queued,
        stats.session_notices_dropped,
        stats.disk_count
    ));
    lines.push(format!("managed_devid_count={}", disks.len()));
    for disk in disks {
        lines.push(stats_disk_line(disk));
    }
    lines.push(format!("network_mount_count={}", mounts.len()));
    for mount in mounts {
        lines.push(network_mount_line(mount));
    }
    lines
}

fn stats_disk_line(disk: &DiskSnapshot) -> String {
    format!(
        "devid={}, handle={}, disk_bytes={}, sector_size={}, read_only={}, cache_busy={}, pending_write_fragments={}, lifecycle={}, online={}",
        disk.device_id,
        disk.disk_handle,
        disk.disk_size_bytes,
        disk.sector_size,
        bool_to_text(disk.read_only),
        bool_to_text(disk.cache_busy),
        disk.pending_write_fragments,
        disk.lifecycle_text,
        bool_to_text(disk.online)
    )
}

fn disk_line(disk: &DiskSnapshot) -> String {
    format!(
        "devid={}, handle={}, disk_bytes={}, sector_size={}, read_only={}, lifecycle={}, online={}",
        disk.device_id,
        disk.disk_handle,
        disk.disk_size_bytes,
        disk.sector_size,
        bool_to_text(disk.read_only),
        disk.lifecycle_text,
        bool_to_text(disk.online)
    )
}

fn network_mount_line(mount: &NetworkMountResult) -> String {
    format!(
        "network_mount devid={}, server_url={}, disk_id={}, session_id={}, disk_bytes={}, read_only={}, cache_enabled={}, reconnect_enabled={}, raw_limit_bytes={}",
        mount.device_id,
        mount.server_url,
        mount.disk_id,
        mount.session_id,
        mount.disk_size_bytes,
        bool_to_text(mount.read_only),
        bool_to_text(mount.cache_enabled),
        bool_to_text(mount.reconnect_enabled),
        network_core::MAX_DATA_PLANE_RAW_BYTES
    )
}

pub(super) fn print_managed_disks(host: &CliHost) {
    let managed_disks = host.snapshot_managed_disks();
    println!("managed_devid_count={}", managed_disks.len());
    for disk in managed_disks {
        println!("{}", disk_line(&disk));
    }
}

pub(super) fn print_formats(host: &CliHost) {
    let img_host = host.img_host();
    for line in format_list_lines(&img_host.formats(), img_host.load_errors()) {
        println!("{line}");
    }
}

pub(super) fn format_list_lines(
    formats: &[FormatInfo],
    load_errors: &[PluginLoadError],
) -> Vec<String> {
    let mut lines = Vec::with_capacity(formats.len() + load_errors.len() + 1);
    lines.push(format!("file_format_count={}", formats.len()));
    for format in formats {
        let extensions = if format.extensions.is_empty() {
            "(none)".to_string()
        } else {
            format.extensions.join(",")
        };
        let line = match &format.plugin_file {
            Some(plugin_file) => format!(
                "fmt={} source={} extensions={} plugin={}",
                format.name,
                format.source.as_str(),
                extensions,
                plugin_file
            ),
            None => format!(
                "fmt={} source={} extensions={}",
                format.name,
                format.source.as_str(),
                extensions
            ),
        };
        lines.push(line);
    }
    for error in load_errors {
        lines.push(format!(
            "fmt_load_error file={} format={} error={}",
            error.plugin_file,
            error.format.as_deref().unwrap_or("-"),
            error
        ));
    }
    lines
}

pub(super) fn runtime_help_lines() -> Vec<String> {
    vec![
        "commands:".to_string(),
        "  help                               show this help".to_string(),
        "  stats                              print session state, backend stats, managed disks and network mounts".to_string(),
        "  devls                              list managed devids".to_string(),
        "  fmtls                              list built-in and loaded file formats".to_string(),
        format!("  mem {MEM_ARGS}"),
        "                                     create one denseMem or sparse memory disk".to_string(),
        format!("  file {FILE_ARGS}"),
        "                                     create one disk from an existing image file (format matched by extension)".to_string(),
        format!("  auth {AUTH_ARGS}"),
        "                                     authenticate and mount one network disk".to_string(),
        "                                     rocache=true keeps cache on for a read-only disk (default false)".to_string(),
        format!("  cc {CC_ARGS}"),
        "                                     show or update default cache config for future network mounts".to_string(),
        format!("  compact {COMPACT_ARGS}"),
        "                                     set runtime compression for one mounted network disk (single devid only)".to_string(),
        format!("  rm {RM_ARGS}"),
        "                                     remove one disk by devid, or all disks".to_string(),
        "  capture start [path=<file>]        record system read/write requests to .ydcap".to_string(),
        "  capture stop                       flush and close the current .ydcap".to_string(),
        "  capture status                     print current capture state".to_string(),
        "  diag start                         start YDDR diagnostic recording".to_string(),
        "  diag status                        print YDDR and WinAPI provider status".to_string(),
        "  diag stop                          stop and finalize diagnostic recording".to_string(),
        "  exit                               close session and quit".to_string(),
    ]
}

pub(super) fn print_runtime_help() {
    for line in runtime_help_lines() {
        println!("{line}");
    }
}

pub(super) fn bool_to_text(value: bool) -> &'static str {
    if value { "true" } else { "false" }
}
