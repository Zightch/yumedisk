use network_core::config::NetworkRuntimeConfig;

use crate::cli::host::AppResult;
use crate::cli::host::CliHost;
use host_media::NetworkCacheDefaults;

pub(super) fn print_cache_config(prefix: &str, defaults: NetworkCacheDefaults) {
    println!(
        "{} fifo_blocks={}, lru_blocks={}, temps={}, tempio={}, pre_write_slots={}, block_size_bytes={}, dirty_scan_ms={}, pre_write_ttl_ms={}, temp_backend=memory, future_mounts_only=true",
        prefix,
        defaults.fifo_capacity_blocks,
        defaults.lru_capacity_blocks,
        defaults.temp_slots,
        defaults.temp_io_parallelism,
        defaults.pre_write_slots,
        defaults.block_size_bytes,
        defaults.dirty_scan_interval.as_millis(),
        defaults.pre_write_ttl.as_millis()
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
            "debug_disk target={}, disk_bytes={}, sector_size={}, read_only={}, lifecycle={}, online={}",
            disk.target_id,
            disk.disk_size_bytes,
            disk.sector_size,
            bool_to_text(disk.read_only),
            disk.lifecycle_text,
            bool_to_text(disk.online)
        );
        println!(
            "debug_timing target={}, read_copy_ns={}, read_copy_count={}, read_completion_ns={}, read_completion_count={}, read_submit_ns={}, read_submit_count={}, read_batch_slots={}, read_pending_max={}, read_batch_slot_max={}, write_submit_ns={}, write_submit_count={}, write_completion_ns={}, write_completion_count={}, commit_acquire_ns={}, commit_write_ns={}, commit_finish_ns={}, commit_count={}",
            disk.target_id,
            disk.read_copy_ns,
            disk.read_copy_count,
            disk.read_completion_ns,
            disk.read_completion_count,
            disk.read_submit_ns,
            disk.read_submit_count,
            disk.read_batch_slot_count,
            disk.read_pending_max,
            disk.read_batch_slot_max,
            disk.write_submit_ns,
            disk.write_submit_count,
            disk.write_completion_ns,
            disk.write_completion_count,
            disk.commit_acquire_ns,
            disk.commit_write_ns,
            disk.commit_finish_ns,
            disk.commit_count
        );
    }
    for mount in host.network_mounts() {
        println!(
            "debug_network_mount target={}, server_url={}, disk_id={}, session_id={}, read_only={}, cache_enabled={}, raw_limit_bytes={}",
            mount.target_id,
            mount.server_url,
            mount.disk_id,
            mount.session_id,
            bool_to_text(mount.read_only),
            bool_to_text(mount.cache_enabled),
            network_core::protocol::MAX_DATA_PLANE_RAW_BYTES
        );
    }
    for shared in host.snapshot_shared_memory() {
        println!(
            "debug_shared_memory smid={}, size_bytes={}, bound_targets={}",
            shared.smid,
            shared.size_bytes,
            format_target_list(&shared.bound_targets)
        );
    }
    Ok(())
}

pub(super) fn print_managed_disks(host: &CliHost) {
    let managed_disks = host.snapshot_managed_disks();
    println!("managed_target_count={}", managed_disks.len());
    for disk in managed_disks {
        println!(
            "target={}, disk_bytes={}, sector_size={}, read_only={}, lifecycle={}, online={}",
            disk.target_id,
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
        "  auth <server_url> <claim_code> [target=<id>|<id>] [cache=<true|false>] [reconnect=<true|false>]"
    );
    println!("                                     authenticate and mount one network disk");
    println!(
        "  cc [fifo=<n>] [lru=<n>] [temps=<n>] [tempio=<n>] [pre=<n>] [block=<bytes>] [scan=<ms>] [ttl=<ms>]"
    );
    println!(
        "                                     show or update default cache config for future network mounts"
    );
    println!("  nc [compress=<true|false>]");
    println!("                                     show or update network runtime config");
    println!("  sm <size-mib>                      create one shared memory area");
    println!(
        "  mem size=<mib> [ro=<true|false>] [read_split=<bytes>] [depth=<n>] [workers=<n>] [target=<id>]"
    );
    println!("                                     create one denseMem disk");
    println!(
        "  mem smid=<id> [ro=<true|false>] [read_split=<bytes>] [depth=<n>] [workers=<n>] [target=<id>]"
    );
    println!("                                     create one disk from shared memory");
    println!(
        "  protomem size=<mib> [ro=<true|false>] [read_split=<bytes>] [depth=<n>] [workers=<n>] [target=<id>]"
    );
    println!("                                     create one locked-only dense memory disk");
    println!(
        "  file <path> [ro=<true|false>] [read_split=<bytes>] [depth=<n>] [workers=<n>] [target=<id>]"
    );
    println!("                                     create one disk from an existing raw file");
    println!("  rm target=<id>                     remove one disk target");
    println!("  rm target=all                      remove all disk targets");
    println!("  rm smid=<id>                       remove one shared memory area");
    println!("  rm smid=all                        remove all shared memory areas");
    println!("  ls                                 list managed targets");
    println!("  stats                              print aggregated AppKernel counters");
    println!("  debug                              print backend snapshot");
    println!("  diag start                         start YDDR diagnostic recording");
    println!("  diag status                        print YDDR and WinAPI provider status");
    println!("  diag stop                          stop and finalize diagnostic recording");
    println!("  dbg-read target=<id> offset=<bytes> length=<bytes>");
    println!("                                     read raw bytes from shared local backing");
    println!("  dbg-write target=<id> offset=<bytes> hex=<...>");
    println!("                                     write raw bytes into shared local backing");
    println!("  exit                               close session and quit");
}

pub(super) fn bool_to_text(value: bool) -> &'static str {
    if value { "true" } else { "false" }
}

pub(super) fn encode_hex(bytes: &[u8]) -> String {
    let mut text = String::with_capacity(bytes.len() * 2);
    for byte in bytes {
        use std::fmt::Write as _;
        let _ = write!(&mut text, "{:02X}", byte);
    }
    text
}

fn format_target_list(targets: &[u32]) -> String {
    if targets.is_empty() {
        return "none".to_string();
    }
    targets
        .iter()
        .map(|target_id| target_id.to_string())
        .collect::<Vec<_>>()
        .join(",")
}
