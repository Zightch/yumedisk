use std::sync::Arc;
use std::sync::Condvar;
use std::sync::Mutex;
use std::thread;
use std::time::Duration;

use super::TestRoot;
use super::isolated_manager;
use super::isolated_manager_with_recorder;
use super::product_event;
use crate::DiagnosticHub;
use crate::EventPriority;
use crate::IncidentEvent;
use crate::IncidentSeverity;
use crate::ProductEvent;
use crate::ProductRecorder;
use crate::ProductSnapshot;
use crate::RecordOutcome;
use crate::RecorderConfig;
use crate::SessionStoreLimits;
use crate::SnapshotCapture;
use crate::SnapshotEntry;
use crate::decode_product_event;
use crate::read_session;
use crate::runtime::IncidentTrigger;
use crate::runtime::current_monotonic_ticks;
use crate::schema::incident_flag;
use crate::schema::incident_kind;
use crate::schema::incident_summary_flag;
use crate::schema::product_event_kind;
use crate::schema::provider;
use crate::schema::snapshot_flag;

#[test]
fn coordinator_reuses_the_window_id_and_rejects_other_generations() {
    let root = TestRoot::new("incident-window-identity");
    let hub = Arc::new(DiagnosticHub::new());
    let manager = isolated_manager(&root, Vec::new(), Arc::clone(&hub), Duration::from_secs(2));
    let info = manager.start().expect("start incident identity session");
    let coordinator = hub.incident_coordinator();
    let now = current_monotonic_ticks();
    let first = coordinator.activate(
        info.generation,
        now,
        trigger(
            incident_kind::TRANSPORT_FAILURE,
            incident_flag::SOURCE_TRANSPORT,
        ),
    );
    let joined = coordinator.activate(
        info.generation,
        now.saturating_add(1),
        trigger(
            incident_kind::SESSION_UNAVAILABLE,
            incident_flag::SOURCE_SESSION,
        ),
    );

    assert!(first.started);
    assert!(!joined.started);
    assert_eq!(joined.incident_id, first.incident_id);
    assert_eq!(joined.boundary_flag, incident_flag::JOIN);
    assert_eq!(coordinator.status().incident_triggers_joined, 1);

    let wrong_generation = coordinator.activate(
        info.generation.saturating_add(1),
        now,
        trigger(incident_kind::SYSTEM_ERROR, incident_flag::SOURCE_PRODUCT),
    );
    assert_eq!(wrong_generation.incident_id, 0);

    let next = coordinator.activate(
        info.generation,
        first.until_ticks,
        trigger(incident_kind::CACHE_FAILURE, incident_flag::SOURCE_CACHE),
    );
    assert!(next.started);
    assert_ne!(next.incident_id, first.incident_id);
    manager.stop().expect("stop incident identity session");

    let after_stop = coordinator.activate(
        info.generation,
        next.until_ticks,
        trigger(incident_kind::SYSTEM_ERROR, incident_flag::SOURCE_PRODUCT),
    );
    assert_eq!(after_stop.incident_id, 0);
}

#[test]
fn snapshot_callbacks_report_contention_panic_and_budget_without_blocking_stop() {
    let root = TestRoot::new("incident-snapshot-status");
    let hub = Arc::new(DiagnosticHub::new());
    let contended = Arc::new(Mutex::new(()));
    let contended_callback = Arc::clone(&contended);
    let _unavailable_registration = hub
        .register_snapshot_provider(40, 40, move |_| {
            if contended_callback.try_lock().is_ok() {
                captured_snapshot(40)
            } else {
                SnapshotCapture::unavailable(40)
            }
        })
        .expect("register unavailable callback");
    let _panic_registration = hub
        .register_snapshot_provider(41, 41, move |_| -> SnapshotCapture {
            panic!("intentional snapshot callback panic")
        })
        .expect("register panic callback");
    let _slow_registration = hub
        .register_snapshot_provider(42, 42, move |_| {
            thread::sleep(Duration::from_millis(20));
            captured_snapshot(42)
        })
        .expect("register slow callback");
    let manager = isolated_manager(&root, Vec::new(), Arc::clone(&hub), Duration::from_secs(2));
    let recorder = ProductRecorder::new(hub);
    let info = manager.start().expect("start snapshot status session");
    let contention_guard = contended.lock().expect("contended snapshot mutex");
    let incident = recorder.incident(
        recorder.new_operation_context(),
        IncidentEvent::new(
            incident_kind::TRANSPORT_FAILURE,
            IncidentSeverity::ERROR,
            997,
        )
        .with_flags(incident_flag::SOURCE_TRANSPORT | incident_flag::SOURCE_DROP),
        997,
    );
    assert_ne!(incident.incident_id(), 0);
    manager.stop().expect("bounded stop with callback failures");
    drop(contention_guard);

    let status = manager.status();
    assert_eq!(status.incidents.snapshots_unavailable, 3);
    assert_eq!(status.incidents.snapshots_failed, 3);
    assert_eq!(status.incidents.summaries_written, 1);
    let readback = read_session(&info.directory).expect("read callback status session");
    let events = readback
        .event_files
        .iter()
        .flat_map(|file| file.events.iter())
        .filter(|event| event.header.provider_id == provider::PRODUCT)
        .collect::<Vec<_>>();

    assert!(snapshot_has_flag(&events, 40, snapshot_flag::UNAVAILABLE));
    assert!(snapshot_has_flag(&events, 41, snapshot_flag::FAILED));
    assert!(snapshot_has_flag(
        &events,
        42,
        snapshot_flag::BUDGET_EXCEEDED
    ));
    assert!(snapshot_has_flag(
        &events,
        40,
        snapshot_flag::INCIDENT_START
    ));
    assert!(snapshot_has_flag(
        &events,
        40,
        snapshot_flag::INCIDENT_FINAL
    ));
    assert!(snapshot_has_flag(&events, 40, snapshot_flag::SESSION_FINAL));

    let summary = events
        .iter()
        .find_map(|event| {
            if event.header.event_kind != product_event_kind::INCIDENT_SUMMARY {
                return None;
            }
            match decode_product_event(event).expect("decode incident summary") {
                Some(ProductEvent::IncidentSummary(summary)) => Some(summary),
                _ => None,
            }
        })
        .expect("active incident summary");
    assert_ne!(summary.flags & incident_summary_flag::SESSION_STOPPED, 0);
    assert_ne!(summary.flags & incident_flag::SOURCE_PRODUCT, 0);
    assert_ne!(summary.flags & incident_flag::SOURCE_TRANSPORT, 0);
    assert_ne!(summary.flags & incident_flag::SOURCE_DROP, 0);
}

#[test]
fn snapshot_command_queue_drops_excess_work_while_worker_is_busy() {
    let root = TestRoot::new("incident-command-capacity");
    let hub = Arc::new(DiagnosticHub::new());
    let blocked = Arc::new((Mutex::new(BlockedCallback::default()), Condvar::new()));
    let callback_state = Arc::clone(&blocked);
    let _registration = hub
        .register_snapshot_provider(50, 50, move |_| {
            let (lock, changed) = &*callback_state;
            let mut state = lock.lock().expect("blocked callback state");
            state.entered = true;
            changed.notify_all();
            while !state.released {
                state = changed.wait(state).expect("blocked callback wait");
            }
            captured_snapshot(50)
        })
        .expect("register blocking callback");
    let manager = isolated_manager(&root, Vec::new(), Arc::clone(&hub), Duration::from_secs(5));
    let recorder = ProductRecorder::new(Arc::clone(&hub));
    let info = manager.start().expect("start queue capacity session");
    let first = recorder.incident(
        recorder.new_operation_context(),
        IncidentEvent::new(incident_kind::SYSTEM_ERROR, IncidentSeverity::ERROR, 1),
        1,
    );
    assert_ne!(first.incident_id(), 0);

    let (lock, changed) = &*blocked;
    let mut state = lock.lock().expect("wait for callback entry");
    while !state.entered {
        state = changed.wait(state).expect("callback entry wait");
    }
    drop(state);

    let coordinator = hub.incident_coordinator();
    let mut now = coordinator.status().active_until_ticks;
    for code in 2..=40 {
        let activation = coordinator.activate(
            info.generation,
            now,
            trigger(incident_kind::SYSTEM_ERROR, incident_flag::SOURCE_PRODUCT),
        );
        coordinator.request_start_snapshot(activation);
        now = activation.until_ticks;
        assert_ne!(activation.incident_id, 0, "activation {code}");
    }
    assert!(coordinator.status().snapshots_dropped > 0);

    let mut state = lock.lock().expect("release callback");
    state.released = true;
    changed.notify_all();
    drop(state);
    manager.stop().expect("stop queue capacity session");
}

#[test]
fn late_incident_survives_exhausted_normal_capacity_with_dictionary_and_summary() {
    let root = TestRoot::new("late-incident-reserve");
    let hub = Arc::new(DiagnosticHub::new());
    let _snapshot_registration = hub
        .register_snapshot_provider(77, 77, move |_| captured_snapshot(77))
        .expect("register late incident snapshot");
    let recorder_config = RecorderConfig::default()
        .with_queue_capacities(64, 16, 32)
        .with_batch_limits(1, 4 * 1024)
        .with_store_limits(SessionStoreLimits::new(
            64 * 1024,
            64 * 1024,
            24 * 1024,
            16 * 1024,
            64 * 1024,
            1_000,
        ));
    let manager = isolated_manager_with_recorder(
        &root,
        Vec::new(),
        Arc::clone(&hub),
        Duration::from_secs(2),
        recorder_config,
    );
    let recorder = ProductRecorder::new(Arc::clone(&hub));
    let info = manager.start().expect("start late incident session");

    let mut normal_capacity_reached = false;
    for _ in 0..1_000 {
        match hub.record_event(EventPriority::Normal, product_event(2 * 1024)) {
            RecordOutcome::Queued { .. } => thread::sleep(Duration::from_millis(1)),
            RecordOutcome::QueueFull => thread::yield_now(),
            RecordOutcome::CapacityReached => {
                normal_capacity_reached = true;
                break;
            }
            outcome => panic!("unexpected normal capacity outcome: {outcome:?}"),
        }
    }
    assert!(normal_capacity_reached);
    assert_eq!(
        hub.record_event(EventPriority::Critical, product_event(8)),
        RecordOutcome::CapacityReached,
        "ordinary critical events must not consume incident reserve"
    );

    let incident = recorder.incident(
        recorder.new_operation_context(),
        IncidentEvent::new(
            incident_kind::TRANSPORT_FAILURE,
            IncidentSeverity::ERROR,
            997,
        )
        .with_flags(incident_flag::SOURCE_TRANSPORT | incident_flag::SOURCE_DROP),
        997,
    );
    assert!(matches!(incident.outcome(), RecordOutcome::Queued { .. }));
    assert_ne!(incident.incident_id(), 0);
    manager.stop().expect("stop late incident session");

    let readback = read_session(&info.directory).expect("read late incident session");
    assert!(readback.complete);
    let statistics = readback
        .manifest
        .statistics
        .as_ref()
        .expect("late incident statistics");
    assert!(statistics.event_capacity_reached);
    assert!(!statistics.incident_capacity_reached);
    assert!(statistics.recorder.incident_enqueued >= 6);
    assert_eq!(statistics.recorder.incident_dropped_capacity, 0);

    let events = readback
        .event_files
        .iter()
        .flat_map(|file| file.events.iter())
        .collect::<Vec<_>>();
    let incident_event = events
        .iter()
        .find(|event| {
            event.header.incident_id == incident.incident_id()
                && event.header.event_kind == product_event_kind::INCIDENT
        })
        .expect("late incident boundary event");
    assert_ne!(incident_event.header.stack_id, 0);
    assert!(readback.dictionary.records.iter().any(|record| {
        record.id() == incident_event.header.stack_id && record.stack_frames().is_some()
    }));
    assert!(events.iter().any(|event| {
        event.header.incident_id == incident.incident_id()
            && event.header.event_kind == product_event_kind::INCIDENT_SUMMARY
    }));
    assert!(events.iter().any(|event| {
        event.header.incident_id == incident.incident_id()
            && matches!(
                decode_product_event(event),
                Ok(Some(ProductEvent::Snapshot(snapshot)))
                    if snapshot.snapshot().source_id() == 77
                        && snapshot.snapshot().flags() & snapshot_flag::INCIDENT_START != 0
            )
    }));
    assert!(events.iter().any(|event| {
        event.header.incident_id == incident.incident_id()
            && matches!(
                decode_product_event(event),
                Ok(Some(ProductEvent::Snapshot(snapshot)))
                    if snapshot.snapshot().source_id() == 77
                        && snapshot.snapshot().flags() & snapshot_flag::INCIDENT_FINAL != 0
            )
    }));
}

#[test]
fn exhausted_incident_reserve_keeps_marker_and_session_finalization() {
    let root = TestRoot::new("incident-reserve-exhausted");
    let hub = Arc::new(DiagnosticHub::new());
    let recorder_config = RecorderConfig::default()
        .with_queue_capacities(16, 8, 16)
        .with_batch_limits(1, 4 * 1024)
        .with_store_limits(SessionStoreLimits::new(
            16 * 1024,
            16 * 1024,
            512,
            8 * 1024,
            16 * 1024,
            1_000,
        ));
    let manager = isolated_manager_with_recorder(
        &root,
        Vec::new(),
        Arc::clone(&hub),
        Duration::from_secs(2),
        recorder_config,
    );
    let recorder = ProductRecorder::new(Arc::clone(&hub));
    let info = manager.start().expect("start incident capacity session");
    let incident = recorder.incident(
        recorder.new_operation_context(),
        IncidentEvent::new(incident_kind::SYSTEM_ERROR, IncidentSeverity::ERROR, 997),
        997,
    );
    assert!(matches!(incident.outcome(), RecordOutcome::Queued { .. }));
    manager.stop().expect("stop incident capacity session");

    let readback = read_session(&info.directory).expect("read incident capacity session");
    assert!(readback.complete);
    let statistics = readback
        .manifest
        .statistics
        .as_ref()
        .expect("incident capacity statistics");
    assert!(statistics.incident_capacity_reached);
    assert!(statistics.recorder.incident_dropped_capacity > 0);
    let events = readback
        .event_files
        .iter()
        .flat_map(|file| file.events.iter())
        .collect::<Vec<_>>();
    assert!(events.iter().any(|event| {
        event.header.provider_id == provider::CORE
            && event.payload.as_slice() == b"incident_capacity_reached"
    }));
    assert!(events.iter().any(|event| {
        matches!(
            decode_product_event(event),
            Ok(Some(ProductEvent::Snapshot(snapshot)))
                if snapshot.snapshot().flags() & snapshot_flag::SESSION_FINAL != 0
        )
    }));
    assert!(
        readback
            .summary
            .as_deref()
            .expect("incident capacity summary")
            .contains("incident_capacity_reached=true")
    );
}

fn trigger(kind: u32, source_flag: u32) -> IncidentTrigger {
    IncidentTrigger {
        kind,
        severity: IncidentSeverity::ERROR,
        code: 1,
        source_flag,
    }
}

fn captured_snapshot(kind: u32) -> SnapshotCapture {
    SnapshotCapture::Captured(
        ProductSnapshot::new(kind, vec![SnapshotEntry::new(1, i64::from(kind))])
            .expect("bounded test snapshot"),
    )
}

fn snapshot_has_flag(events: &[&crate::EventRecord], source_id: u32, flag: u32) -> bool {
    events.iter().any(|event| {
        matches!(
            decode_product_event(event),
            Ok(Some(ProductEvent::Snapshot(snapshot)))
                if snapshot.snapshot().source_id() == source_id
                    && snapshot.snapshot().flags() & flag != 0
        )
    })
}

#[derive(Default)]
struct BlockedCallback {
    entered: bool,
    released: bool,
}
