use std::sync::Arc;
use std::thread;
use std::time::Duration;

use super::TestRoot;
use super::isolated_manager;
use crate::DiagnosticHub;
use crate::EventPriority;
use crate::EventRecord;
use crate::IncidentEvent;
use crate::IncidentSeverity;
use crate::ProductEvent;
use crate::ProductRecorder;
use crate::ProductSnapshot;
use crate::RecordOutcome;
use crate::RuntimePoint;
use crate::SnapshotEntry;
use crate::decode_product_event;
use crate::read_session;
use crate::schema::product_event_kind;
use crate::schema::provider;
use crate::schema::runtime_boundary;
use crate::schema::snapshot_flag;
use crate::schema::span_flag;

#[test]
fn keeps_correlation_across_queue_thread_io_and_winapi() {
    let root = TestRoot::new("product-correlation");
    let hub = Arc::new(DiagnosticHub::new());
    let recorder = ProductRecorder::new(Arc::clone(&hub));
    let manager = isolated_manager(&root, Vec::new(), Arc::clone(&hub), Duration::from_secs(1));
    let info = manager.start().expect("start product correlation session");
    let context = recorder
        .new_operation_context()
        .with_request_id(101)
        .with_frame_id(102)
        .with_product_session_id(103);
    assert_ne!(context.operation_id(), 0);

    assert_queued(
        recorder.instant(
            EventPriority::Normal,
            context,
            RuntimePoint::new(runtime_boundary::APPLICATION_REQUEST, 1)
                .with_operation_kind(0x28)
                .with_range(4096, 8192),
        ),
    );
    assert_queued(recorder.instant(
        EventPriority::Normal,
        context,
        RuntimePoint::new(runtime_boundary::QUEUE, 1).with_lane(2),
    ));

    let worker_recorder = recorder.clone();
    let worker_hub = Arc::clone(&hub);
    let worker = thread::spawn(move || {
        let io_span = worker_recorder.start_span(
            EventPriority::Normal,
            context,
            RuntimePoint::new(runtime_boundary::IO, 1).with_size_bytes(8192),
        );
        let span_id = io_span.span_id();
        let winapi_event = EventRecord::new(
            io_span.context().event_header(provider::WINAPI, 0x701),
            Vec::new(),
        )
        .expect("simulated WinAPI event");
        assert_queued(worker_hub.record_event(EventPriority::Normal, winapi_event));
        assert_queued(io_span.finish(0));
        span_id
    });
    let io_span_id = worker.join().expect("join product I/O worker");

    assert_queued(recorder.instant(
        EventPriority::Normal,
        context,
        RuntimePoint::new(runtime_boundary::APPLICATION_REQUEST, 2),
    ));
    manager.stop().expect("stop product correlation session");

    let readback = read_session(&info.directory).expect("read product correlation session");
    let events: Vec<_> = readback
        .event_files
        .iter()
        .flat_map(|file| file.events.iter())
        .filter(|event| {
            (event.header.provider_id == provider::PRODUCT
                || event.header.provider_id == provider::WINAPI)
                && event.header.snapshot_id == 0
        })
        .collect();
    assert_eq!(events.len(), 6);
    for event in &events {
        assert_eq!(event.header.operation_id, context.operation_id());
        assert_eq!(event.header.request_id, context.request_id());
        assert_eq!(event.header.frame_id, context.frame_id());
        assert_eq!(
            event.header.product_session_id,
            context.product_session_id()
        );
        assert_eq!(event.header.session_generation, info.generation);
    }

    let span_events: Vec<_> = events
        .iter()
        .filter(|event| {
            matches!(
                event.header.event_kind,
                product_event_kind::SPAN_BEGIN | product_event_kind::SPAN_END
            )
        })
        .collect();
    assert_eq!(span_events.len(), 2);
    assert!(
        span_events
            .iter()
            .all(|event| event.header.span_id == io_span_id)
    );
    let winapi = events
        .iter()
        .find(|event| event.header.provider_id == provider::WINAPI)
        .expect("simulated WinAPI event persisted");
    assert_eq!(winapi.header.span_id, io_span_id);

    #[cfg(windows)]
    {
        let main_thread_id = events
            .iter()
            .find(|event| {
                matches!(
                    decode_product_event(event),
                    Ok(Some(ProductEvent::Instant(RuntimePoint {
                        boundary: runtime_boundary::APPLICATION_REQUEST,
                        action: 1,
                        ..
                    })))
                )
            })
            .expect("application request event")
            .header
            .thread_id;
        let worker_thread_id = winapi.header.thread_id;
        assert_ne!(main_thread_id, 0);
        assert_ne!(worker_thread_id, 0);
        assert_ne!(main_thread_id, worker_thread_id);
        assert!(
            span_events
                .iter()
                .all(|event| event.header.thread_id == worker_thread_id)
        );
    }
}

#[test]
fn spans_pair_ids_and_propagate_nested_parent_context() {
    let root = TestRoot::new("product-nested-spans");
    let hub = Arc::new(DiagnosticHub::new());
    let recorder = ProductRecorder::new(Arc::clone(&hub));
    let manager = isolated_manager(&root, Vec::new(), hub, Duration::from_secs(1));
    let info = manager.start().expect("start nested span session");
    let context = recorder.new_operation_context().with_request_id(201);

    let parent = recorder.start_span(
        EventPriority::Normal,
        context,
        RuntimePoint::new(runtime_boundary::APPLICATION_REQUEST, 1),
    );
    let parent_id = parent.span_id();
    let child = recorder.start_span(
        EventPriority::Normal,
        parent.context(),
        RuntimePoint::new(runtime_boundary::IO, 1),
    );
    let child_id = child.span_id();
    assert_ne!(parent_id, child_id);
    assert_eq!(child.context().span_id(), child_id);
    assert_queued(child.finish(7));
    assert_queued(parent.finish(0));
    manager.stop().expect("stop nested span session");

    let readback = read_session(&info.directory).expect("read nested span session");
    let spans: Vec<_> = readback
        .event_files
        .iter()
        .flat_map(|file| file.events.iter())
        .filter_map(
            |event| match decode_product_event(event).expect("decode product event") {
                Some(ProductEvent::SpanBegin(span)) | Some(ProductEvent::SpanEnd(span)) => {
                    Some((event, span))
                }
                _ => None,
            },
        )
        .collect();
    assert_eq!(spans.len(), 4);
    assert_eq!(
        spans
            .iter()
            .filter(|(_, span)| span.span_id == parent_id)
            .count(),
        2
    );
    assert!(
        spans
            .iter()
            .filter(|(_, span)| span.span_id == parent_id)
            .all(|(event, span)| event.header.span_id == parent_id && span.parent_span_id == 0)
    );
    assert_eq!(
        spans
            .iter()
            .filter(|(_, span)| span.span_id == child_id)
            .count(),
        2
    );
    assert!(
        spans
            .iter()
            .filter(|(_, span)| span.span_id == child_id)
            .all(|(event, span)| {
                event.header.span_id == child_id && span.parent_span_id == parent_id
            })
    );
}

#[test]
fn incident_snapshot_and_abandoned_span_keep_causal_identity() {
    let root = TestRoot::new("product-incident");
    let hub = Arc::new(DiagnosticHub::new());
    let recorder = ProductRecorder::new(Arc::clone(&hub));
    let manager = isolated_manager(&root, Vec::new(), hub, Duration::from_secs(1));
    let info = manager.start().expect("start product incident session");
    let context = recorder.new_operation_context().with_request_id(301);

    let abandoned_span_id = {
        let span = recorder.start_span(
            EventPriority::Normal,
            context,
            RuntimePoint::new(runtime_boundary::DROP_DECISION, 1),
        );
        assert_queued(span.begin_outcome());
        span.span_id()
    };
    let incident = recorder.incident(
        context,
        IncidentEvent::new(41, IncidentSeverity::ERROR, 997),
        997,
    );
    assert_ne!(incident.incident_id(), 0);
    assert_queued(incident.outcome());
    let snapshot = recorder.snapshot(
        incident.context(),
        ProductSnapshot::new(42, vec![SnapshotEntry::new(43, 44)]).expect("product snapshot"),
    );
    assert_ne!(snapshot.snapshot_id(), 0);
    assert_eq!(
        snapshot.context().incident_id(),
        incident.context().incident_id()
    );
    assert_queued(snapshot.outcome());
    manager.stop().expect("stop product incident session");

    let readback = read_session(&info.directory).expect("read product incident session");
    let events: Vec<_> = readback
        .event_files
        .iter()
        .flat_map(|file| file.events.iter())
        .filter(|event| event.header.provider_id == provider::PRODUCT)
        .collect();
    let abandoned_end = events
        .iter()
        .find_map(
            |event| match decode_product_event(event).expect("decode product event") {
                Some(ProductEvent::SpanEnd(span)) if span.span_id == abandoned_span_id => {
                    Some((event, span))
                }
                _ => None,
            },
        )
        .expect("abandoned span end");
    assert_eq!(abandoned_end.0.header.span_id, abandoned_span_id);
    assert_eq!(
        abandoned_end.1.flags & span_flag::ABANDONED,
        span_flag::ABANDONED
    );

    let incident_event = events
        .iter()
        .find(|event| event.header.event_kind == product_event_kind::INCIDENT)
        .expect("incident event");
    assert_eq!(incident_event.header.incident_id, incident.incident_id());
    assert_eq!(incident_event.header.result_code, 997);
    #[cfg(windows)]
    {
        assert_ne!(abandoned_end.0.header.stack_id, 0);
        assert_ne!(incident_event.header.stack_id, 0);
        for stack_id in [
            abandoned_end.0.header.stack_id,
            incident_event.header.stack_id,
        ] {
            assert!(
                readback
                    .dictionary
                    .records
                    .iter()
                    .any(|record| record.id() == stack_id && record.stack_frames().is_some()),
                "stack dictionary {stack_id}"
            );
        }
    }
    let snapshot_event = events
        .iter()
        .find(|event| event.header.event_kind == product_event_kind::SNAPSHOT)
        .expect("snapshot event");
    assert_eq!(snapshot_event.header.incident_id, incident.incident_id());
    assert_eq!(snapshot_event.header.snapshot_id, snapshot.snapshot_id());
    match decode_product_event(snapshot_event).expect("decode snapshot event") {
        Some(ProductEvent::Snapshot(decoded)) => {
            assert_eq!(decoded.snapshot_id(), snapshot.snapshot_id());
        }
        other => panic!("expected snapshot event, got {other:?}"),
    }
}

#[test]
fn recorder_created_before_start_tracks_the_dynamic_session() {
    let root = TestRoot::new("product-dynamic-recorder");
    let hub = Arc::new(DiagnosticHub::new());
    let recorder = ProductRecorder::new(Arc::clone(&hub));
    let context = recorder.new_operation_context();
    assert_eq!(
        recorder.instant(
            EventPriority::Normal,
            context,
            RuntimePoint::new(runtime_boundary::SESSION_LIFECYCLE, 1),
        ),
        RecordOutcome::Disabled
    );

    let manager = isolated_manager(&root, Vec::new(), hub, Duration::from_secs(1));
    let info = manager.start().expect("start dynamic product session");
    assert_queued(recorder.instant(
        EventPriority::Normal,
        context,
        RuntimePoint::new(runtime_boundary::SESSION_LIFECYCLE, 2),
    ));
    manager.stop().expect("stop dynamic product session");

    let readback = read_session(&info.directory).expect("read dynamic product session");
    let product_events = readback
        .event_files
        .iter()
        .flat_map(|file| file.events.iter())
        .filter(|event| event.header.provider_id == provider::PRODUCT)
        .filter(|event| event.header.snapshot_id == 0)
        .count();
    assert_eq!(product_events, 1);
}

#[test]
fn operation_span_and_incident_contexts_do_not_cross_session_generations() {
    let root = TestRoot::new("product-generation-boundary");
    let hub = Arc::new(DiagnosticHub::new());
    let recorder = ProductRecorder::new(Arc::clone(&hub));
    let manager = isolated_manager(&root, Vec::new(), hub, Duration::from_secs(1));

    let first = manager.start().expect("start first product session");
    let context = recorder.new_operation_context().with_request_id(401);
    let span = recorder.start_span(
        EventPriority::Normal,
        context,
        RuntimePoint::new(runtime_boundary::IO, 1),
    );
    assert_queued(span.begin_outcome());
    let incident = recorder.incident(
        context,
        IncidentEvent::new(51, IncidentSeverity::ERROR, 997),
        997,
    );
    assert_queued(incident.outcome());
    manager.stop().expect("stop first product session");

    let second = manager.start().expect("start second product session");
    assert_eq!(span.finish(0), RecordOutcome::Disabled);
    assert_eq!(
        recorder.instant(
            EventPriority::Normal,
            context,
            RuntimePoint::new(runtime_boundary::APPLICATION_REQUEST, 2),
        ),
        RecordOutcome::Disabled
    );
    let late_snapshot = recorder.snapshot(
        incident.context(),
        ProductSnapshot::new(52, vec![SnapshotEntry::new(53, 54)]).expect("late product snapshot"),
    );
    assert_eq!(late_snapshot.outcome(), RecordOutcome::Disabled);
    manager.stop().expect("stop second product session");

    let first_readback = read_session(&first.directory).expect("read first product session");
    let first_kinds: Vec<_> = first_readback
        .event_files
        .iter()
        .flat_map(|file| file.events.iter())
        .filter(|event| event.header.provider_id == provider::PRODUCT)
        .map(|event| event.header.event_kind)
        .collect();
    assert!(first_kinds.contains(&product_event_kind::SPAN_BEGIN));
    assert!(first_kinds.contains(&product_event_kind::INCIDENT));
    assert!(!first_kinds.contains(&product_event_kind::SPAN_END));
    assert!(first_kinds.contains(&product_event_kind::SNAPSHOT));
    assert!(
        first_readback
            .event_files
            .iter()
            .flat_map(|file| file.events.iter())
            .all(|event| event.header.snapshot_id != late_snapshot.snapshot_id())
    );

    let second_readback = read_session(&second.directory).expect("read second product session");
    let second_product_events: Vec<_> = second_readback
        .event_files
        .iter()
        .flat_map(|file| file.events.iter())
        .filter(|event| event.header.provider_id == provider::PRODUCT)
        .collect();
    assert_eq!(second_product_events.len(), 1);
    match decode_product_event(second_product_events[0]).expect("decode session final snapshot") {
        Some(ProductEvent::Snapshot(snapshot)) => {
            assert_ne!(
                snapshot.snapshot().flags() & snapshot_flag::SESSION_FINAL,
                0
            );
        }
        other => panic!("expected session final snapshot, got {other:?}"),
    }
}

#[test]
fn base_session_completes_without_product_runtime_events() {
    let root = TestRoot::new("base-session-no-product-events");
    let hub = Arc::new(DiagnosticHub::new());
    let manager = isolated_manager(&root, Vec::new(), hub, Duration::from_secs(1));
    let info = manager.start().expect("start base session");
    manager.stop().expect("stop base session");

    let readback = read_session(&info.directory).expect("read base session");
    assert!(readback.complete);
    let product_events: Vec<_> = readback
        .event_files
        .iter()
        .flat_map(|file| file.events.iter())
        .filter(|event| event.header.provider_id == provider::PRODUCT)
        .collect();
    assert_eq!(product_events.len(), 1);
    match decode_product_event(product_events[0]).expect("decode base session final snapshot") {
        Some(ProductEvent::Snapshot(snapshot)) => {
            assert_ne!(
                snapshot.snapshot().flags() & snapshot_flag::SESSION_FINAL,
                0
            );
        }
        other => panic!("expected session final snapshot, got {other:?}"),
    }
}

fn assert_queued(outcome: RecordOutcome) {
    assert!(
        matches!(outcome, RecordOutcome::Queued { .. }),
        "expected queued diagnostic record, got {outcome:?}"
    );
}
