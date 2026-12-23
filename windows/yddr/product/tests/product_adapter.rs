use std::fs;
use std::path::PathBuf;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::Ordering;
use std::time::SystemTime;
use std::time::UNIX_EPOCH;

use network_core::ConnectionDiagnosticSnapshot;
use network_core::NetworkDisconnectDiagnostic;
use network_core::NetworkDisconnectReason;
use yddr::DiagnosticManagerConfig;
use yddr::EventPriority;
use yddr::ProductEvent;
use yddr::RuntimePoint;
use yddr::decode_product_event;
use yddr::incident_flag;
use yddr::incident_kind;
use yddr::install_process_session_manager;
use yddr::read_session;
use yddr::runtime_boundary;
use yddr::snapshot_kind;
use yddr_product::NetworkMountDiagnosticSnapshot;

static NEXT_ROOT: AtomicU64 = AtomicU64::new(1);

#[test]
fn product_operations_and_neutral_snapshots_share_one_diagnostic_session() {
    let root = temporary_root();
    fs::create_dir_all(&root).expect("create product adapter test root");
    let _registrations = yddr_product::register_host_snapshot_providers(
        || None,
        || {
            Some(NetworkMountDiagnosticSnapshot {
                connection_count: 1,
                connected_connection_count: 1,
                mounted_disk_count: 2,
                cached_disk_count: 1,
                terminal_session_count: 0,
                pending_cleanup_count: 0,
                pending_data_changed_count: 0,
            })
        },
    );
    let manager = install_process_session_manager(
        DiagnosticManagerConfig::new(&root, "yddr-product-test"),
        Vec::new(),
    )
    .expect("install isolated product diagnostics");

    assert!(
        yddr_product::start_operation(
            EventPriority::Normal,
            RuntimePoint::new(
                runtime_boundary::APPLICATION_REQUEST,
                yddr_product::application_action::MOUNT_DISK,
            ),
            None,
        )
        .is_none(),
        "stopped diagnostics must not create product spans"
    );

    let info = manager.start().expect("start product diagnostic session");
    let span = yddr_product::start_operation(
        EventPriority::Normal,
        RuntimePoint::new(
            runtime_boundary::APPLICATION_REQUEST,
            yddr_product::application_action::MOUNT_DISK,
        ),
        None,
    )
    .expect("running diagnostics should create a product span");
    let operation_id = span.context().operation_id();
    let request_id = span.context().request_id();
    yddr_product::finish_operation(Some(span), 0);
    yddr_product::record_appkernel_session_broken(-1);
    let disconnect_reason = NetworkDisconnectReason::HeartbeatTimeout;
    yddr_product::record_network_disconnect(NetworkDisconnectDiagnostic {
        reason: disconnect_reason,
        reason_kind: disconnect_reason.code(),
        connection: ConnectionDiagnosticSnapshot::default(),
    });
    manager.stop().expect("stop product diagnostic session");

    let readback = read_session(&info.directory).expect("read product diagnostic session");
    let events = readback
        .event_files
        .iter()
        .flat_map(|file| file.events.iter())
        .filter_map(|event| {
            decode_product_event(event)
                .expect("decode product event")
                .map(|decoded| (event, decoded))
        })
        .collect::<Vec<_>>();

    let correlated_span_events = events
        .iter()
        .filter(|(event, decoded)| {
            matches!(
                decoded,
                ProductEvent::SpanBegin(_) | ProductEvent::SpanEnd(_)
            ) && event.header.operation_id == operation_id
                && event.header.request_id == request_id
        })
        .count();
    assert_ne!(operation_id, 0);
    assert_eq!(operation_id, request_id);
    assert_eq!(correlated_span_events, 2);
    assert!(events.iter().any(|(_, decoded)| {
        matches!(
            decoded,
            ProductEvent::Snapshot(snapshot)
                if snapshot.snapshot().snapshot_kind() == snapshot_kind::NETWORK_MOUNTS
        )
    }));
    let reason_code = i64::from(disconnect_reason.code());
    assert!(events.iter().any(|(_, decoded)| {
        matches!(
            decoded,
            ProductEvent::Instant(point)
                if point.boundary == runtime_boundary::CONNECTION_LIFECYCLE
                    && point.action == yddr_product::connection_action::DISCONNECTED
                    && point.value == reason_code
        )
    }));
    assert!(events.iter().any(|(_, decoded)| {
        matches!(
            decoded,
            ProductEvent::Incident(incident)
                if incident.incident_kind == incident_kind::TRANSPORT_FAILURE
                    && incident.flags & incident_flag::SOURCE_TRANSPORT != 0
                    && incident.flags
                        & (incident_flag::SOURCE_SESSION
                            | incident_flag::SOURCE_CACHE
                            | incident_flag::SOURCE_DROP)
                        == 0
                    && incident.trigger_code == disconnect_reason.code() as u64
        )
    }));
    assert!(events.iter().any(|(_, decoded)| {
        matches!(
            decoded,
            ProductEvent::Snapshot(snapshot)
                if snapshot.snapshot().snapshot_kind() == snapshot_kind::NETWORK_CONNECTION
                    && snapshot
                        .snapshot()
                        .entries()
                        .iter()
                        .any(|entry| entry.field_id == 48 && entry.value == 0)
        )
    }));

    fs::remove_dir_all(root).expect("remove product adapter test root");
}

fn temporary_root() -> PathBuf {
    let sequence = NEXT_ROOT.fetch_add(1, Ordering::Relaxed);
    let timestamp = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .expect("test clock")
        .as_nanos();
    std::env::temp_dir().join(format!(
        "yddr-product-adapter-{}-{timestamp}-{sequence}",
        std::process::id()
    ))
}
