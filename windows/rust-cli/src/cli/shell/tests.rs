use std::time::Duration;

use backend_rust::ManagedDiskEvent;
use backend_rust::ManagedDiskEventType;

use super::parse::dense_memory_warning;
use super::parse::parse_auth_args;
use super::parse::parse_cache_config_args;
use super::parse::parse_create_file_disk_args;
use super::parse::parse_create_memory_disk_args;
use super::parse::parse_debug_args;
use super::parse::parse_diagnostic_command;
use super::parse::parse_network_config_args;
use super::parse::parse_remove_args;
use super::parse::tokenize_command_line;
use super::parse::CacheConfigCommand;
use super::parse::CaptureCommand;
use super::parse::DebugCommand;
use super::parse::DiagnosticCommand;
use super::parse::NetworkConfigCommand;
use super::parse::NetworkConfigUpdate;
use super::parse::RemoveCommand;
use super::reap::drain_disk_events;
use crate::cli::host::poll::adopt_staging_and_ack;
use crate::cli::host::poll::AdoptAck;
use crate::cli::host::CreateLocalDiskSource;
use crate::cli::host::RemoveDeviceSelector;
use host_media::NetworkCacheDefaults;

#[test]
fn parse_auth_args_accepts_optional_devid() {
    let parsed = parse_auth_args(&[
        "zydn://127.0.0.1:9736",
        "A1b2C3d4E5f6G7h8abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ab",
        "3",
    ])
    .expect("parse should succeed");
    assert_eq!(parsed.server_url, "zydn://127.0.0.1:9736");
    assert_eq!(parsed.device_id, Some(3));
    assert!(parsed.cache_enabled);
    assert!(!parsed.read_only_cache_enabled);
    assert!(!parsed.reconnect_enabled);
}

#[test]
fn parse_auth_args_accepts_read_only_cache_toggle() {
    let parsed = parse_auth_args(&[
        "zydn://127.0.0.1:9736",
        "A1b2C3d4E5f6G7h8abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ab",
        "cache=true",
        "rocache=true",
    ])
    .expect("parse should succeed");
    assert!(parsed.cache_enabled);
    assert!(parsed.read_only_cache_enabled);
}

#[test]
fn parse_auth_args_accepts_cache_toggle_and_keyed_devid() {
    let parsed = parse_auth_args(&[
        "zydn://127.0.0.1:9736",
        "A1b2C3d4E5f6G7h8abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ab",
        "cache=false",
        "devid=5",
    ])
    .expect("parse should succeed");
    assert_eq!(parsed.server_url, "zydn://127.0.0.1:9736");
    assert_eq!(parsed.device_id, Some(5));
    assert!(!parsed.cache_enabled);
    assert!(!parsed.reconnect_enabled);
}

#[test]
fn parse_auth_args_accepts_reconnect_toggle() {
    let parsed = parse_auth_args(&[
        "zydn://127.0.0.1:9736",
        "A1b2C3d4E5f6G7h8abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ab",
        "cache=false",
        "reconnect=true",
    ])
    .expect("parse should succeed");
    assert!(!parsed.cache_enabled);
    assert!(parsed.reconnect_enabled);
}

#[test]
fn parse_auth_args_rejects_duplicate_or_invalid_reconnect() {
    let claim_code =
        "A1b2C3d4E5f6G7h8abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ab";
    assert_eq!(
        parse_auth_args(&[
            "zydn://127.0.0.1:9736",
            claim_code,
            "reconnect=true",
            "reconnect=false",
        ])
        .expect_err("duplicate reconnect should fail"),
        "duplicate reconnect"
    );
    assert_eq!(
        parse_auth_args(&["zydn://127.0.0.1:9736", claim_code, "reconnect=maybe"])
            .expect_err("invalid reconnect should fail"),
        "invalid bool: maybe"
    );
}

#[test]
fn parse_auth_args_requires_server_url_and_claim_code() {
    let error = parse_auth_args(&["zydn://127.0.0.1:9736"]).expect_err("parse should fail");
    assert_eq!(
        error,
        "auth requires <server_url> <claim_code> [devid=<id>|<id>] [cache=<true|false>]"
            .to_string()
            + " [rocache=<true|false>] [reconnect=<true|false>]"
    );
}

#[test]
fn parse_create_memory_disk_args_accepts_size_and_devid() {
    let parsed =
        parse_create_memory_disk_args(&["size=64", "ro=true", "devid=5"])
            .expect("parse should succeed");
    match parsed.source {
        CreateLocalDiskSource::SizeMib(size_mib) => assert_eq!(size_mib, 64),
        other => panic!("unexpected source: {:?}", other),
    }
    assert!(parsed.read_only);
    assert_eq!(parsed.device_id, Some(5));
}

#[test]
fn dense_memory_warning_starts_above_one_gib() {
    assert!(dense_memory_warning(1024).is_none());
    assert!(dense_memory_warning(1025).is_some());
}

#[test]
fn parse_create_file_disk_args_accepts_file_path() {
    let parsed =
        parse_create_file_disk_args(&["C:\\temp path\\disk image.img", "ro=true", "devid=7"])
            .expect("parse should succeed");
    match parsed.source {
        CreateLocalDiskSource::FilePath(path) => {
            assert_eq!(path, "C:\\temp path\\disk image.img")
        }
        other => panic!("unexpected source: {:?}", other),
    }
    assert!(parsed.read_only);
    assert_eq!(parsed.device_id, Some(7));
}

#[test]
fn tokenize_command_line_preserves_quoted_file_paths() {
    let tokens = tokenize_command_line("file \"C:\\temp path\\disk image.img\" ro=true")
        .expect("tokenize should succeed");
    assert_eq!(
        tokens,
        vec![
            "file".to_string(),
            "C:\\temp path\\disk image.img".to_string(),
            "ro=true".to_string(),
        ]
    );
}

#[test]
fn tokenize_command_line_rejects_unterminated_quotes() {
    let error =
        tokenize_command_line("file \"C:\\temp path\\disk.img").expect_err("tokenize should fail");
    assert_eq!(error, "unterminated quote: \"");
}

#[test]
fn parse_diagnostic_command_accepts_exact_lifecycle_commands() {
    assert_eq!(
        parse_diagnostic_command(&["start"]).expect("parse start"),
        DiagnosticCommand::Start
    );
    assert_eq!(
        parse_diagnostic_command(&["STATUS"]).expect("parse status"),
        DiagnosticCommand::Status
    );
    assert_eq!(
        parse_diagnostic_command(&["stop"]).expect("parse stop"),
        DiagnosticCommand::Stop
    );
    assert_eq!(
        parse_diagnostic_command(&[]).expect_err("missing command"),
        "diag requires start|status|stop"
    );
    assert_eq!(
        parse_diagnostic_command(&["start", "extra"]).expect_err("extra argument"),
        "diag requires start|status|stop"
    );
}

#[test]
fn parse_debug_args_defaults_to_snapshot() {
    assert_eq!(
        parse_debug_args(&[]).expect("empty debug should parse"),
        DebugCommand::Snapshot
    );
}

#[test]
fn parse_debug_args_accepts_capture_lifecycle_commands() {
    assert_eq!(
        parse_debug_args(&["capture", "start"]).expect("capture start"),
        DebugCommand::Capture(CaptureCommand::Start { path: None })
    );
    assert_eq!(
        parse_debug_args(&["capture", "start", "path=C:\\Temp\\disk.ydcap"])
            .expect("capture start with path"),
        DebugCommand::Capture(CaptureCommand::Start {
            path: Some("C:\\Temp\\disk.ydcap".to_string())
        })
    );
    assert_eq!(
        parse_debug_args(&["CAPTURE", "STATUS"]).expect("capture status"),
        DebugCommand::Capture(CaptureCommand::Status)
    );
    assert_eq!(
        parse_debug_args(&["capture", "stop"]).expect("capture stop"),
        DebugCommand::Capture(CaptureCommand::Stop)
    );
}

#[test]
fn parse_debug_args_rejects_unknown_capture_forms() {
    assert_eq!(
        parse_debug_args(&["nope"]).expect_err("unknown debug argument"),
        "debug requires no argument or capture start|stop|status"
    );
    assert_eq!(
        parse_debug_args(&["capture"]).expect_err("missing capture command"),
        "debug capture requires start|stop|status"
    );
    assert_eq!(
        parse_debug_args(&["capture", "start", "path="]).expect_err("empty path"),
        "debug capture start path must not be empty"
    );
    assert_eq!(
        parse_debug_args(&["capture", "start", "file=C:\\Temp\\disk.ydcap"])
            .expect_err("unknown key"),
        "debug capture start requires [path=<file>]"
    );
    assert_eq!(
        parse_debug_args(&["capture", "stop", "extra"]).expect_err("extra argument"),
        "debug capture requires start|stop|status"
    );
}

#[test]
fn parse_remove_args_accepts_devid_selectors() {
    match parse_remove_args(&["devid=all"]).expect("devid=all should parse") {
        RemoveCommand::Device(RemoveDeviceSelector::All) => {}
        _ => panic!("unexpected remove devid selector"),
    }

    match parse_remove_args(&["devid=9"]).expect("devid=9 should parse") {
        RemoveCommand::Device(RemoveDeviceSelector::One(device_id)) => {
            assert_eq!(device_id, 9)
        }
        _ => panic!("unexpected remove devid selector"),
    }
}

#[test]
fn parse_cache_config_args_shows_current_config_when_empty() {
    let parsed = parse_cache_config_args(&[], NetworkCacheDefaults::default())
        .expect("parse should succeed");
    assert_eq!(parsed, CacheConfigCommand::Show);
}

#[test]
fn parse_cache_config_args_updates_partial_fields() {
    let parsed = parse_cache_config_args(
        &["fifo=16", "block=65536", "flushlimit=1048576", "ttl=3000"],
        NetworkCacheDefaults::default(),
    )
    .expect("parse should succeed");

    match parsed {
        CacheConfigCommand::Update(defaults) => {
            assert_eq!(defaults.fifo_capacity_blocks, 16);
            assert_eq!(defaults.lru_capacity_blocks, 768 * 8);
            // 与 cache::DEFAULT_FLUSH_IO_PARALLELISM 保持一致。
            assert_eq!(defaults.flush_io_parallelism, 4);
            assert_eq!(defaults.readahead_bytes, 32 * 1024);
            assert_eq!(defaults.large_read_bypass_bytes, 64 * 1024);
            assert_eq!(defaults.large_write_bypass_bytes, 64 * 1024);
            assert_eq!(defaults.flush_pending_limit_bytes, 1048576);
            assert_eq!(defaults.block_size_bytes, 65536);
            assert_eq!(defaults.dirty_scan_interval, Duration::from_millis(100));
            assert_eq!(defaults.flush_merge_ttl, Duration::from_millis(3000));
        }
        other => panic!("unexpected cache config command: {:?}", other),
    }
}

#[test]
fn parse_cache_config_args_updates_scan_interval() {
    let parsed = parse_cache_config_args(&["scan=2000"], NetworkCacheDefaults::default())
        .expect("parse should succeed");

    match parsed {
        CacheConfigCommand::Update(defaults) => {
            assert_eq!(defaults.dirty_scan_interval, Duration::from_millis(2000));
            // 与 cache::DEFAULT_FLUSH_IO_PARALLELISM 保持一致。
            assert_eq!(defaults.flush_io_parallelism, 4);
            assert_eq!(defaults.flush_merge_ttl, Duration::from_secs(3));
        }
        other => panic!("unexpected cache config command: {:?}", other),
    }
}

#[test]
fn parse_cache_config_args_clamps_intervals_to_effective_minimum() {
    let parsed = parse_cache_config_args(&["scan=20", "ttl=20"], NetworkCacheDefaults::default())
        .expect("parse should succeed");

    match parsed {
        CacheConfigCommand::Update(defaults) => {
            assert_eq!(defaults.dirty_scan_interval, Duration::from_millis(100));
            assert_eq!(defaults.flush_merge_ttl, Duration::from_millis(100));
        }
        other => panic!("unexpected cache config command: {:?}", other),
    }
}

#[test]
fn parse_cache_config_args_updates_flush_and_bypass_settings() {
    let parsed = parse_cache_config_args(
        &[
            "flushio=12",
            "flushbatch=2097152",
            "readahead=16384",
            "bigread=0",
            "bigwrite=32768",
        ],
        NetworkCacheDefaults::default(),
    )
    .expect("parse should succeed");

    match parsed {
        CacheConfigCommand::Update(defaults) => {
            assert_eq!(defaults.flush_io_parallelism, 12);
            assert_eq!(defaults.flush_batch_max_bytes, 2097152);
            assert_eq!(defaults.readahead_bytes, 16384);
            assert_eq!(defaults.large_read_bypass_bytes, 0);
            assert_eq!(defaults.large_write_bypass_bytes, 32768);
        }
        other => panic!("unexpected cache config command: {:?}", other),
    }
}

#[test]
fn parse_cache_config_args_rejects_invalid_values() {
    let error = parse_cache_config_args(&["flushio=0"], NetworkCacheDefaults::default())
        .expect_err("parse should fail");
    assert_eq!(error, "flushio must be greater than 0");

    let error = parse_cache_config_args(&["flushlimit=0"], NetworkCacheDefaults::default())
        .expect_err("parse should fail");
    assert_eq!(error, "flushlimit must be greater than 0");

    let error = parse_cache_config_args(&["scan=0"], NetworkCacheDefaults::default())
        .expect_err("parse should fail");
    assert_eq!(error, "scan must be greater than 0");

    let error = parse_cache_config_args(&["ttl=0"], NetworkCacheDefaults::default())
        .expect_err("parse should fail");
    assert_eq!(error, "ttl must be greater than 0");
}

#[test]
fn parse_cache_config_args_rejects_unknown_keys() {
    let error = parse_cache_config_args(&["mode=fifo"], NetworkCacheDefaults::default())
        .expect_err("parse should fail");
    assert_eq!(
        error,
        "cc requires [fifo=<blocks>] [lru=<blocks>] [flushio=<n>] [block=<bytes>] [scan=<ms>] [ttl=<ms>] [flushlimit=<bytes>] [flushbatch=<bytes>] [readahead=<bytes>] [bigread=<bytes>] [bigwrite=<bytes>]"
    );
}

#[test]
fn parse_network_config_args_shows_current_config_when_empty() {
    let parsed = parse_network_config_args(&[]).expect("parse should succeed");
    assert_eq!(parsed, NetworkConfigCommand::Show);
}

#[test]
fn parse_network_config_args_updates_compression_flag() {
    let parsed = parse_network_config_args(&["compress=false"]).expect("parse should succeed");
    assert_eq!(
        parsed,
        NetworkConfigCommand::Update(NetworkConfigUpdate {
            compression_enabled: Some(false),
        })
    );
}

#[test]
fn parse_network_config_args_updates_compression() {
    let parsed = parse_network_config_args(&["compress=true"]).expect("parse should succeed");
    assert_eq!(
        parsed,
        NetworkConfigCommand::Update(NetworkConfigUpdate {
            compression_enabled: Some(true),
        })
    );
}

#[test]
fn parse_network_config_args_rejects_duplicate_keys() {
    let error = parse_network_config_args(&["compress=true", "compress=false"])
        .expect_err("parse should fail");
    assert_eq!(error, "nc requires [compress=<true|false>]");
}

#[test]
fn parse_network_config_args_rejects_unknown_keys() {
    let error = parse_network_config_args(&["cache=false"]).expect_err("parse should fail");
    assert_eq!(error, "nc requires [compress=<true|false>]");
}

#[test]
fn disk_event_loop_continues_after_adopt_failure() {
    let events = [
        ManagedDiskEvent {
            event_type: ManagedDiskEventType::StopPending,
            device_id: 3,
            disk_runtime_id: 0,
            flags: 0,
            attempt: 0,
            status: 0,
        },
        ManagedDiskEvent {
            event_type: ManagedDiskEventType::StopResult,
            device_id: 3,
            disk_runtime_id: 0,
            flags: 1,
            attempt: 1,
            status: -1073741823,
        },
        ManagedDiskEvent {
            event_type: ManagedDiskEventType::DeviceRemoved,
            device_id: 4,
            disk_runtime_id: 0,
            flags: 0,
            attempt: 0,
            status: 0,
        },
    ];
    let mut events = events.into_iter();
    let mut handled = Vec::new();
    let mut reported = Vec::new();

    let processed = drain_disk_events(
        || Ok::<_, String>(events.next()),
        |event| {
            handled.push(event.event_type);
            if event.event_type == ManagedDiskEventType::StopPending {
                let ack = adopt_staging_and_ack(
                    event.device_id,
                    |_device_id, _timeout| None,
                    |device_id, status, adopted, remaining| {
                        reported.push((device_id, status, adopted, remaining));
                        true
                    },
                );
                assert_eq!(ack, AdoptAck::Rejected);
            }
        },
    )
    .expect("poll should not fail");

    assert_eq!(processed, 3);
    assert_eq!(
        handled,
        vec![
            ManagedDiskEventType::StopPending,
            ManagedDiskEventType::StopResult,
            ManagedDiskEventType::DeviceRemoved,
        ]
    );
    assert_eq!(reported, vec![(3, 1, 0, 0)]);
}
