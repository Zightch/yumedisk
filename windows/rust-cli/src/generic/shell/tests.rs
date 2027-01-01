use std::time::Duration;

use backend_rust::DiskSnapshot;
use backend_rust::SessionStats;

use super::output::format_list_lines;
use super::output::runtime_help_lines;
use super::output::stats_lines;
use super::parse::CacheConfigCommand;
use super::parse::CaptureCommand;
use super::parse::CompactCommand;
use super::parse::DiagnosticCommand;
use super::parse::MEM_ARGS;
use super::parse::RemoveCommand;
use super::parse::dense_memory_warning;
use super::parse::parse_auth_args;
use super::parse::parse_cache_config_args;
use super::parse::parse_capture_args;
use super::parse::parse_compact_args;
use super::parse::parse_create_file_disk_args;
use super::parse::parse_create_memory_disk_args;
use super::parse::parse_diagnostic_command;
use super::parse::parse_remove_args;
use super::parse::tokenize_command_line;
use super::reap::drain_disk_events;
use crate::backend::CreateLocalDiskSource;
use crate::backend::NetworkMountResult;
use crate::backend::RemoveDeviceSelector;
use crate::backend::remove_device_sequence;
use host_media::CacheConfig;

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
    let parsed = parse_create_memory_disk_args(&["size=64", "ro=true", "devid=5"])
        .expect("parse should succeed");
    match parsed.source {
        CreateLocalDiskSource::SizeMib(size_mib) => assert_eq!(size_mib, 64),
        other => panic!("unexpected source: {:?}", other),
    }
    assert!(parsed.read_only);
    assert_eq!(parsed.device_id, Some(5));
}

#[test]
fn parse_create_memory_disk_args_accepts_sparse() {
    let parsed =
        parse_create_memory_disk_args(&["size=64", "sparse=true"]).expect("parse should succeed");
    assert!(parsed.sparse);
}

#[test]
fn parse_create_memory_disk_usage_matches_help_and_mentions_sparse() {
    let error = parse_create_memory_disk_args(&[]).expect_err("missing size should fail");
    assert_eq!(error, format!("mem requires {MEM_ARGS}"));
    assert!(error.contains("sparse=<true|false>"));
    let help = runtime_help_lines().join("\n");
    assert!(help.contains(&format!("mem {MEM_ARGS}")));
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
fn parse_create_file_disk_args_accepts_repair_toggle() {
    let parsed = parse_create_file_disk_args(&["disk.vdi", "repair=true", "repair=false"])
        .expect_err("duplicate repair should fail");
    assert_eq!(parsed, "duplicate repair");

    let parsed = parse_create_file_disk_args(&["disk.vdi", "repair=true"])
        .expect("repair=true should parse");
    assert!(parsed.repair);

    let parsed = parse_create_file_disk_args(&["disk.vdi"]).expect("default repair is false");
    assert!(!parsed.repair);

    let error = parse_create_file_disk_args(&["disk.vdi", "repair=maybe"])
        .expect_err("invalid repair bool should fail");
    assert_eq!(error, "invalid bool: maybe");

    let memory_error = parse_create_memory_disk_args(&["size=64", "repair=true"])
        .expect_err("mem must reject repair");
    assert!(memory_error.starts_with("mem requires "));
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
fn parse_capture_args_accepts_lifecycle_commands_as_top_level() {
    assert_eq!(
        parse_capture_args(&["start"]).expect("capture start"),
        CaptureCommand::Start { path: None }
    );
    assert_eq!(
        parse_capture_args(&["start", "path=C:\\Temp\\disk.ydcap"])
            .expect("capture start with path"),
        CaptureCommand::Start {
            path: Some("C:\\Temp\\disk.ydcap".to_string())
        }
    );
    assert_eq!(
        parse_capture_args(&["STATUS"]).expect("capture status"),
        CaptureCommand::Status
    );
    assert_eq!(
        parse_capture_args(&["stop"]).expect("capture stop"),
        CaptureCommand::Stop
    );
}

#[test]
fn parse_capture_args_rejects_unknown_forms() {
    assert_eq!(
        parse_capture_args(&[]).expect_err("missing capture command"),
        "capture requires start|stop|status"
    );
    assert_eq!(
        parse_capture_args(&["start", "path="]).expect_err("empty path"),
        "capture start path must not be empty"
    );
    assert_eq!(
        parse_capture_args(&["start", "file=C:\\Temp\\disk.ydcap"]).expect_err("unknown key"),
        "capture start requires [path=<file>]"
    );
    assert_eq!(
        parse_capture_args(&["stop", "extra"]).expect_err("extra argument"),
        "capture requires start|stop|status"
    );
    assert_eq!(
        parse_capture_args(&["nope"]).expect_err("unknown command"),
        "capture requires start|stop|status"
    );
}

#[test]
fn parse_compact_args_requires_explicit_single_devid() {
    assert_eq!(
        parse_compact_args(&["devid=3", "true"]).expect("enable compact"),
        CompactCommand {
            device_id: 3,
            compression_enabled: true,
        }
    );
    assert_eq!(
        parse_compact_args(&["devid=3", "false"]).expect("disable compact"),
        CompactCommand {
            device_id: 3,
            compression_enabled: false,
        }
    );

    for args in [vec!["devid=all", "true"], vec!["devid=ALL", "false"]] {
        let error = parse_compact_args(&args).expect_err("devid=all must be rejected");
        assert!(error.contains("single devid"), "unexpected error: {error}");
        assert!(error.contains("devid=all"), "unexpected error: {error}");
    }
    assert_eq!(
        parse_compact_args(&["devid=3"]).expect_err("missing value"),
        "compact requires devid=<id> <true|false>"
    );
    assert_eq!(
        parse_compact_args(&["devid=3", "true", "extra"]).expect_err("extra argument"),
        "compact requires devid=<id> <true|false>"
    );
    assert_eq!(
        parse_compact_args(&["devid=3", "maybe"]).expect_err("invalid bool"),
        "invalid bool: maybe"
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
fn remove_device_sequence_continues_after_a_failed_disk() {
    let mut attempted = Vec::new();
    let reports = remove_device_sequence(vec![1, 2, 3], |device_id| {
        attempted.push(device_id);
        if device_id == 2 {
            Err("remove-failed(0x80000011)".to_string())
        } else {
            Ok(())
        }
    });
    assert_eq!(attempted, vec![1, 2, 3], "all disks must be attempted");
    assert_eq!(reports.len(), 3);
    assert!(reports[0].succeeded());
    assert!(!reports[1].succeeded());
    assert_eq!(reports[1].device_id, 2);
    assert_eq!(
        reports[1].error.as_deref(),
        Some("remove-failed(0x80000011)")
    );
    assert!(reports[2].succeeded());
}

#[test]
fn stats_output_contains_session_stats_disks_and_network_mounts() {
    let stats = SessionStats {
        heartbeat_sent: 7,
        responses_queued: 3,
        disk_count: 1,
        ..SessionStats::default()
    };
    let disks = vec![DiskSnapshot {
        device_id: 4,
        disk_handle: 9,
        disk_size_bytes: 4096,
        sector_size: 512,
        read_only: false,
        cache_busy: false,
        pending_write_fragments: 0,
        lifecycle_text: "online".to_string(),
        online: true,
    }];
    let mounts = vec![NetworkMountResult {
        device_id: 4,
        server_url: "zydn://127.0.0.1:9736".to_string(),
        disk_id: "A1b2C3d4E5f6G7h8".to_string(),
        session_id: 4,
        disk_size_bytes: 4096,
        read_only: false,
        cache_enabled: true,
        reconnect_enabled: false,
    }];

    let output = stats_lines(
        "lifecycle=running session_id=11 heartbeat=true",
        &stats,
        &disks,
        &mounts,
    )
    .join("\n");
    assert!(output.contains("session_state lifecycle=running session_id=11"));
    assert!(output.contains("heartbeat_sent=7"));
    assert!(output.contains("disk_count=1"));
    assert!(output.contains("managed_devid_count=1"));
    assert!(output.contains("devid=4, handle=9"));
    assert!(output.contains("network_mount_count=1"));
    assert!(output.contains("network_mount devid=4, server_url=zydn://127.0.0.1:9736"));
    assert!(output.contains("read_only=false, cache_enabled=true, reconnect_enabled=false"));
}

#[test]
fn runtime_help_matches_commands_and_has_no_removed_commands() {
    let help = runtime_help_lines().join("\n");
    for command in [
        "help",
        "stats",
        "devls",
        "fmtls",
        "mem ",
        "file ",
        "auth ",
        "cc ",
        "compact ",
        "rm ",
        "capture start",
        "diag start",
        "exit",
    ] {
        assert!(help.contains(command), "help missing {command}:\n{help}");
    }
    for removed in ["  ls ", "  query", "  debug", "  nc ", "  test "] {
        assert!(
            !help.contains(removed),
            "help still documents {removed}:\n{help}"
        );
    }
}

#[test]
fn format_list_lines_print_builtin_and_plugin_formats() {
    use img_host::FormatInfo;
    use img_host::FormatSource;
    use img_host::PluginLoadError;
    use img_host::PluginLoadErrorKind;

    let formats = vec![
        FormatInfo {
            name: "raw".to_string(),
            extensions: vec![".img".to_string(), ".raw".to_string()],
            source: FormatSource::Builtin,
            plugin_file: None,
        },
        FormatInfo {
            name: "vdi".to_string(),
            extensions: vec![".vdi".to_string()],
            source: FormatSource::Plugin,
            plugin_file: Some("yumedisk-img.vdi.dll".to_string()),
        },
    ];
    let errors = vec![PluginLoadError {
        plugin_file: "yumedisk-img.badabi.dll".to_string(),
        format: Some("badabi".to_string()),
        kind: PluginLoadErrorKind::AbiVersionMismatch {
            actual: 0,
            expected: 1,
        },
    }];

    let lines = format_list_lines(&formats, &errors);
    assert_eq!(lines[0], "file_format_count=2");
    assert_eq!(lines[1], "fmt=raw source=builtin extensions=.img,.raw");
    assert_eq!(
        lines[2],
        "fmt=vdi source=plugin extensions=.vdi plugin=yumedisk-img.vdi.dll"
    );
    assert!(lines[3].starts_with("fmt_load_error file=yumedisk-img.badabi.dll format=badabi error="));
    assert!(lines[3].contains("ABI version 0, expected 1"));
}

#[test]
fn parse_cache_config_args_shows_current_config_when_empty() {
    let parsed =
        parse_cache_config_args(&[], CacheConfig::default()).expect("parse should succeed");
    assert_eq!(parsed, CacheConfigCommand::Show);
}

#[test]
fn parse_cache_config_args_updates_partial_fields() {
    let parsed = parse_cache_config_args(
        &["fifo=16", "block=65536", "flushlimit=1048576", "ttl=3000"],
        CacheConfig::default(),
    )
    .expect("parse should succeed");

    match parsed {
        CacheConfigCommand::Update(defaults) => {
            assert_eq!(defaults.fifo_capacity_blocks, 16);
            assert_eq!(defaults.lru_capacity_blocks, 768 * 8);
            assert_eq!(defaults.flush_io_parallelism, 4);
            assert_eq!(defaults.readahead_bytes, 64 * 1024);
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
    let parsed = parse_cache_config_args(&["scan=2000"], CacheConfig::default())
        .expect("parse should succeed");

    match parsed {
        CacheConfigCommand::Update(defaults) => {
            assert_eq!(defaults.dirty_scan_interval, Duration::from_millis(2000));
            assert_eq!(defaults.flush_io_parallelism, 4);
            assert_eq!(defaults.flush_merge_ttl, Duration::from_secs(3));
        }
        other => panic!("unexpected cache config command: {:?}", other),
    }
}

#[test]
fn parse_cache_config_args_clamps_intervals_to_effective_minimum() {
    let parsed = parse_cache_config_args(&["scan=20", "ttl=20"], CacheConfig::default())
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
        CacheConfig::default(),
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
    let error = parse_cache_config_args(&["flushio=0"], CacheConfig::default())
        .expect_err("parse should fail");
    assert_eq!(error, "flushio must be greater than 0");

    let error = parse_cache_config_args(&["flushlimit=0"], CacheConfig::default())
        .expect_err("parse should fail");
    assert_eq!(error, "flushlimit must be greater than 0");

    let error = parse_cache_config_args(&["scan=0"], CacheConfig::default())
        .expect_err("parse should fail");
    assert_eq!(error, "scan must be greater than 0");

    let error =
        parse_cache_config_args(&["ttl=0"], CacheConfig::default()).expect_err("parse should fail");
    assert_eq!(error, "ttl must be greater than 0");
}

#[test]
fn parse_cache_config_args_rejects_unknown_keys() {
    let error = parse_cache_config_args(&["mode=fifo"], CacheConfig::default())
        .expect_err("parse should fail");
    assert_eq!(
        error,
        "cc requires [fifo=<blocks>] [lru=<blocks>] [flushio=<n>] [block=<bytes>] [scan=<ms>] [ttl=<ms>] [flushlimit=<bytes>] [flushbatch=<bytes>] [readahead=<bytes>] [bigread=<bytes>] [bigwrite=<bytes>]"
    );
}

#[test]
fn disk_event_loop_continues_after_event_handler_error() {
    #[derive(Debug, Clone, Copy, PartialEq, Eq)]
    enum FakeEvent {
        StopRequest,
        StopResult,
        DeviceRemoved,
    }
    let events = [
        FakeEvent::StopRequest,
        FakeEvent::StopResult,
        FakeEvent::DeviceRemoved,
    ];
    let mut events = events.into_iter();
    let mut handled = Vec::new();
    let mut failed_attempts = 0;

    let processed = drain_disk_events(
        || Ok::<_, String>(events.next()),
        |event| {
            handled.push(*event);
            /* 处理器内部标记的失败不结束循环。 */
            if *event == FakeEvent::StopRequest {
                failed_attempts += 1;
            }
        },
    )
    .expect("poll should not fail");

    assert_eq!(processed, 3);
    assert_eq!(
        handled,
        vec![
            FakeEvent::StopRequest,
            FakeEvent::StopResult,
            FakeEvent::DeviceRemoved,
        ]
    );
    assert_eq!(failed_attempts, 1);
}

#[test]
fn stats_lines_works_with_no_disks_or_mounts() {
    let output = stats_lines("lifecycle=closed", &SessionStats::default(), &[], &[]).join("\n");
    assert!(output.contains("session_state lifecycle=closed"));
    assert!(output.contains("managed_devid_count=0"));
    assert!(output.contains("network_mount_count=0"));
}
