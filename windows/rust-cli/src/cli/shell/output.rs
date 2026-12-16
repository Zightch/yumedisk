use network_core::config::NetworkRuntimeConfig;

use crate::cli::host::AppResult;
use crate::cli::host::CaptureStatus;
use crate::cli::host::CliHost;
use host_media::NetworkCacheDefaults;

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

pub(super) fn print_cache_config(prefix: &str, defaults: NetworkCacheDefaults) {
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

pub(super) fn print_network_config(prefix: &str, runtime: NetworkRuntimeConfig) {
    println!(
        "{} compression_enabled={}, realtime=true, scope=host",
        prefix,
        bool_to_text(runtime.compression_enabled),
    );
}

pub(super) fn print_stats(host: &CliHost) -> AppResult<()> {
    let stats = host.query_backend_stats()?;
    println!(
        "heartbeat_sent={}, command_failures={}, protocol_failures={}, responses_queued={}, responses_dropped={}, session_notices_queued={}, session_notices_dropped={}, disk_count={}",
        stats.heartbeat_sent,
        stats.command_failures,
        stats.protocol_failures,
        stats.responses_queued,
        stats.responses_dropped,
        stats.session_notices_queued,
        stats.session_notices_dropped,
        stats.disk_count
    );
    Ok(())
}

pub(super) fn print_debug(host: &CliHost) -> AppResult<()> {
    let snapshot = host.query_debug_snapshot()?;
    println!("debug_session {}", snapshot.session_state_text);
    println!(
        "debug_stats heartbeat_sent={}, command_failures={}, protocol_failures={}, responses_queued={}, responses_dropped={}, session_notices_queued={}, session_notices_dropped={}, disk_count={}",
        snapshot.stats.heartbeat_sent,
        snapshot.stats.command_failures,
        snapshot.stats.protocol_failures,
        snapshot.stats.responses_queued,
        snapshot.stats.responses_dropped,
        snapshot.stats.session_notices_queued,
        snapshot.stats.session_notices_dropped,
        snapshot.stats.disk_count
    );
    for disk in snapshot.disks {
        println!(
            "debug_disk devid={}, handle={}, disk_bytes={}, sector_size={}, read_only={}, lifecycle={}, online={}",
            disk.device_id,
            disk.disk_handle,
            disk.disk_size_bytes,
            disk.sector_size,
            bool_to_text(disk.read_only),
            disk.lifecycle_text,
            bool_to_text(disk.online)
        );
    }
    for mount in host.network_mounts() {
        println!(
            "debug_network_mount devid={}, server_url={}, disk_id={}, session_id={}, read_only={}, cache_enabled={}, raw_limit_bytes={}",
            mount.device_id,
            mount.server_url,
            mount.disk_id,
            mount.session_id,
            bool_to_text(mount.read_only),
            bool_to_text(mount.cache_enabled),
            network_core::protocol::MAX_DATA_PLANE_RAW_BYTES
        );
    }
    Ok(())
}

pub(super) fn print_managed_disks(host: &CliHost) {
    let managed_disks = host.snapshot_managed_disks();
    println!("managed_devid_count={}", managed_disks.len());
    for disk in managed_disks {
        println!(
            "devid={}, handle={}, disk_bytes={}, sector_size={}, read_only={}, lifecycle={}, online={}",
            disk.device_id,
            disk.disk_handle,
            disk.disk_size_bytes,
            disk.sector_size,
            bool_to_text(disk.read_only),
            disk.lifecycle_text,
            bool_to_text(disk.online)
        );
    }
}

pub(super) fn print_runtime_help() {
    println!("commands:");
    println!("  help                               show this help");
    println!("  query                              print AppKernel session state");
    println!(
        "  auth <server_url> <claim_code> [devid=<id>|<id>] [cache=<true|false>] [rocache=<true|false>] [reconnect=<true|false>]"
    );
    println!("                                     authenticate and mount one network disk");
    println!(
        "                                     rocache=true keeps cache on for a read-only disk (default false)"
    );
    println!(
        "  cc [fifo=<n>] [lru=<n>] [flushio=<n>] [block=<bytes>] [scan=<ms>] [ttl=<ms>] [flushlimit=<bytes>] [flushbatch=<bytes>] [readahead=<bytes>] [bigread=<bytes>] [bigwrite=<bytes>]"
    );
    println!(
        "                                     show or update default cache config for future network mounts"
    );
    println!("  nc [compress=<true|false>]");
    println!("                                     show or update network runtime config");
    println!(
        "  mem size=<mib> [ro=<true|false>] [page=<true|false>] [depth=<n>] [workers=<n>] [devid=<id>]"
    );
    println!("                                     create one denseMem disk");
    println!(
        "  file <path> [ro=<true|false>] [depth=<n>] [workers=<n>] [devid=<id>]"
    );
    println!("                                     create one disk from an existing raw file");
    println!("  rm devid=<id>                     remove one disk by devid");
    println!("  rm devid=all                      remove all disks by devid");
    println!("  ls                                 list managed devids");
    println!("  stats                              print aggregated AppKernel counters");
    println!("  debug                              print backend snapshot");
    println!("  debug capture start [path=<file>]  record system read/write requests to .ydcap");
    println!("  debug capture stop                 flush and close the current .ydcap");
    println!("  debug capture status               print current capture state");
    println!("  diag start                         start YDDR diagnostic recording");
    println!("  diag status                        print YDDR and WinAPI provider status");
    println!("  diag stop                          stop and finalize diagnostic recording");
    println!("  test <sub> [key=value ...]         start a backend stress test (see test list)");
    println!("  test stop                          request stop and join test threads");
    println!("  test status                        print test counters, progress and diagnostics");
    println!("  test list                          list test subcommands and parameters");
    println!("  exit                               close session and quit");
}

pub(super) fn bool_to_text(value: bool) -> &'static str {
    if value {
        "true"
    } else {
        "false"
    }
}
