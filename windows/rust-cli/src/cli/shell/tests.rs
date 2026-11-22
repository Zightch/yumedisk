use std::time::Duration;

use backend_rust::ManagedDiskEvent;
use backend_rust::ManagedDiskEventType;

use super::parse::CacheConfigCommand;
use super::parse::DebugReadCommand;
use super::parse::DebugWriteCommand;
use super::parse::DiagnosticCommand;
use super::parse::NetworkConfigCommand;
use super::parse::NetworkConfigUpdate;
use super::parse::RemoveCommand;
use super::parse::dense_memory_warning;
use super::parse::parse_auth_args;
use super::parse::parse_cache_config_args;
use super::parse::parse_create_file_disk_args;
use super::parse::parse_create_memory_disk_args;
use super::parse::parse_create_protogenetic_memory_disk_args;
use super::parse::parse_debug_read_args;
use super::parse::parse_debug_write_args;
use super::parse::parse_diagnostic_command;
use super::parse::parse_network_config_args;
use super::parse::parse_remove_args;
use super::parse::tokenize_command_line;
use super::reap::drain_disk_events;
use crate::cli::host::CreateLocalDiskSource;
use crate::cli::host::RemoveSharedMemorySelector;
use crate::cli::host::RemoveTargetSelector;
use crate::cli::host::poll::AdoptAck;
use crate::cli::host::poll::adopt_staging_and_ack;
use host_media::NetworkCacheDefaults;

#[test]
fn parse_auth_args_accepts_optional_target() {
    let parsed = parse_auth_args(&[
        "zydn://127.0.0.1:9736",
        "A1b2C3d4E5f6G7h8abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ab",
        "3",
    ])
    .expect("parse should succeed");
    assert_eq!(parsed.server_url, "zydn://127.0.0.1:9736");
    assert_eq!(parsed.target_id, Some(3));
    assert!(parsed.cache_enabled);
    assert!(!parsed.reconnect_enabled);
}

#[test]
fn parse_auth_args_accepts_cache_toggle_and_keyed_target() {
    let parsed = parse_auth_args(&[
        "zydn://127.0.0.1:9736",
        "A1b2C3d4E5f6G7h8abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ab",
        "cache=false",
        "target=5",
    ])
    .expect("parse should succeed");
    assert_eq!(parsed.server_url, "zydn://127.0.0.1:9736");
    assert_eq!(parsed.target_id, Some(5));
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
        "auth requires <server_url> <claim_code> [target=<id>|<id>] [cache=<true|false>]"
            .to_string()
            + " [reconnect=<true|false>]"
    );
}

#[test]
fn parse_create_memory_disk_args_accepts_size_and_target() {
    let parsed =
        parse_create_memory_disk_args(&["size=64", "ro=true", "read_split=65536", "target=5"])
            .expect("parse should succeed");
    match parsed.source {
        CreateLocalDiskSource::SizeMib(size_mib) => assert_eq!(size_mib, 64),
        other => panic!("unexpected source: {:?}", other),
    }
    assert!(parsed.read_only);
    assert_eq!(parsed.read_split_bytes, 65536);
    assert_eq!(parsed.target_id, Some(5));
}

#[test]
fn parse_create_memory_disk_args_accepts_smid() {
    let parsed = parse_create_memory_disk_args(&["smid=7"]).expect("parse should succeed");
    match parsed.source {
        CreateLocalDiskSource::SharedMemoryId(smid) => assert_eq!(smid, 7),
        other => panic!("unexpected source: {:?}", other),
    }
    assert!(!parsed.read_only);
    assert_eq!(parsed.read_split_bytes, 0);
    assert_eq!(parsed.target_id, None);
}

#[test]
fn parse_create_protogenetic_memory_disk_args_accepts_size_and_options() {
    let parsed = parse_create_protogenetic_memory_disk_args(&[
        "size=64",
        "ro=true",
        "read_split=65536",
        "target=5",
    ])
    .expect("parse should succeed");
    match parsed.source {
        CreateLocalDiskSource::ProtogeneticMemorySizeMib(size_mib) => {
            assert_eq!(size_mib, 64);
        }
        other => panic!("unexpected source: {:?}", other),
    }
    assert!(parsed.read_only);
    assert_eq!(parsed.read_split_bytes, 65536);
    assert_eq!(parsed.target_id, Some(5));
}

#[test]
fn parse_create_protogenetic_memory_disk_args_rejects_other_sources() {
    let error = parse_create_protogenetic_memory_disk_args(&["smid=7"])
        .expect_err("smid is not a protomem source");
    assert!(error.contains("protomem requires size=<mib>"));
}

#[test]
fn dense_memory_warning_starts_above_one_gib() {
    assert!(dense_memory_warning(1024).is_none());
    assert!(dense_memory_warning(1025).is_some());
}

#[test]
fn parse_create_file_disk_args_accepts_file_path() {
    let parsed =
        parse_create_file_disk_args(&["C:\\temp path\\disk image.img", "ro=true", "target=7"])
            .expect("parse should succeed");
    match parsed.source {
        CreateLocalDiskSource::FilePath(path) => {
            assert_eq!(path, "C:\\temp path\\disk image.img")
        }
        other => panic!("unexpected source: {:?}", other),
    }
    assert!(parsed.read_only);
    assert_eq!(parsed.read_split_bytes, 0);
    assert_eq!(parsed.target_id, Some(7));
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
fn parse_remove_args_accepts_target_and_smid_selectors() {
    match parse_remove_args(&["target=all"]).expect("target=all should parse") {
        RemoveCommand::Target(RemoveTargetSelector::All) => {}
        _ => panic!("unexpected remove target selector"),
    }

    match parse_remove_args(&["smid=9"]).expect("smid=9 should parse") {
        RemoveCommand::SharedMemory(RemoveSharedMemorySelector::One(smid)) => {
            assert_eq!(smid, 9)
        }
        _ => panic!("unexpected remove shared selector"),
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
        &["fifo=16", "block=65536", "pre=96", "ttl=3000"],
        NetworkCacheDefaults::default(),
    )
    .expect("parse should succeed");

    match parsed {
        CacheConfigCommand::Update(defaults) => {
            assert_eq!(defaults.fifo_capacity_blocks, 16);
            assert_eq!(defaults.lru_capacity_blocks, 768);
            assert_eq!(defaults.temp_slots, 384);
            assert_eq!(defaults.temp_io_parallelism, 64);
            assert_eq!(defaults.pre_write_slots, 96);
            assert_eq!(defaults.block_size_bytes, 65536);
            assert_eq!(defaults.dirty_scan_interval, Duration::from_millis(50));
            assert_eq!(defaults.pre_write_ttl, Duration::from_millis(3000));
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
            assert_eq!(defaults.temp_io_parallelism, 64);
            assert_eq!(defaults.pre_write_ttl, Duration::from_secs(3));
        }
        other => panic!("unexpected cache config command: {:?}", other),
    }
}

#[test]
fn parse_cache_config_args_updates_temp_budgets() {
    let parsed =
        parse_cache_config_args(&["temps=96", "tempio=12"], NetworkCacheDefaults::default())
            .expect("parse should succeed");

    match parsed {
        CacheConfigCommand::Update(defaults) => {
            assert_eq!(defaults.temp_slots, 96);
            assert_eq!(defaults.temp_io_parallelism, 12);
        }
        other => panic!("unexpected cache config command: {:?}", other),
    }
}

#[test]
fn parse_cache_config_args_rejects_invalid_values() {
    let error = parse_cache_config_args(&["temps=0"], NetworkCacheDefaults::default())
        .expect_err("parse should fail");
    assert_eq!(error, "temps must be greater than 0");

    let error = parse_cache_config_args(&["tempio=0"], NetworkCacheDefaults::default())
        .expect_err("parse should fail");
    assert_eq!(error, "tempio must be greater than 0");

    let error = parse_cache_config_args(&["pre=0"], NetworkCacheDefaults::default())
        .expect_err("parse should fail");
    assert_eq!(error, "pre must be greater than 0");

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
        "cc requires [fifo=<blocks>] [lru=<blocks>] [temps=<slots>] [tempio=<n>] [pre=<slots>] [block=<bytes>] [scan=<ms>] [ttl=<ms>]"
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
fn parse_debug_read_args_accepts_target_offset_and_length() {
    let parsed = parse_debug_read_args(&["target=4", "offset=512", "length=16"])
        .expect("parse should succeed");
    assert_eq!(
        parsed,
        DebugReadCommand {
            target_id: 4,
            offset: 512,
            length: 16,
        }
    );
}

#[test]
fn parse_debug_write_args_decodes_hex_payload() {
    let parsed = parse_debug_write_args(&["target=3", "offset=8", "hex=0xAA-bb_cc:dd"])
        .expect("parse should succeed");
    assert_eq!(
        parsed,
        DebugWriteCommand {
            target_id: 3,
            offset: 8,
            bytes: vec![0xAA, 0xBB, 0xCC, 0xDD],
        }
    );
}

#[test]
fn disk_event_loop_continues_after_adopt_failure() {
    let events = [
        ManagedDiskEvent {
            event_type: ManagedDiskEventType::StopPending,
            target_id: 3,
            disk_runtime_id: 0,
            flags: 0,
            attempt: 0,
            status: 0,
        },
        ManagedDiskEvent {
            event_type: ManagedDiskEventType::TargetRemoved,
            target_id: 4,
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
                    event.target_id,
                    |_target_id, _timeout| None,
                    |target_id, status, adopted, remaining| {
                        reported.push((target_id, status, adopted, remaining));
                        true
                    },
                );
                assert_eq!(ack, AdoptAck::Rejected);
            }
        },
    )
    .expect("poll should not fail");

    assert_eq!(processed, 2);
    assert_eq!(
        handled,
        vec![
            ManagedDiskEventType::StopPending,
            ManagedDiskEventType::TargetRemoved,
        ]
    );
    assert_eq!(reported, vec![(3, 1, 0, 0)]);
}
