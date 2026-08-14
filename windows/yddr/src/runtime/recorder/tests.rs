use std::time::Duration;
use std::time::Instant;

use super::EventPriority;
use super::RecordOutcome;
use super::RecorderConfig;
use super::create_recorder;
use crate::DictionaryRecord;
use crate::EVENT_SCHEMA_MAJOR;
use crate::EventHeader;
use crate::EventRecord;
use crate::SessionStoreLimits;
use crate::schema::provider;

#[test]
fn stalled_consumer_never_blocks_and_critical_has_reserved_capacity() {
    let config = RecorderConfig::default().with_queue_capacities(2, 1, 1);
    let (recorder, _receivers) = create_recorder(7, &config);
    let started = Instant::now();

    assert!(matches!(
        recorder.record_event(EventPriority::Normal, event()),
        RecordOutcome::Queued { sequence: Some(1) }
    ));
    assert!(matches!(
        recorder.record_event(EventPriority::Normal, event()),
        RecordOutcome::Queued { sequence: Some(2) }
    ));
    assert_eq!(
        recorder.record_event(EventPriority::Normal, event()),
        RecordOutcome::QueueFull
    );
    assert!(matches!(
        recorder.record_event(EventPriority::Critical, event()),
        RecordOutcome::Queued { sequence: Some(4) }
    ));
    assert_eq!(
        recorder.record_event(EventPriority::Critical, event()),
        RecordOutcome::QueueFull
    );
    assert!(started.elapsed() < Duration::from_secs(1));

    let metrics = recorder.metrics();
    assert_eq!(metrics.normal_enqueued, 2);
    assert_eq!(metrics.critical_enqueued, 1);
    assert_eq!(metrics.normal_dropped_full, 1);
    assert_eq!(metrics.critical_dropped_full, 1);
    assert_eq!(metrics.normal_max_depth, 2);
    assert_eq!(metrics.critical_max_depth, 1);
}

#[test]
fn recorder_rejects_stale_schema_and_closed_events_before_queueing() {
    let config = RecorderConfig::default().with_queue_capacities(4, 2, 2);
    let (recorder, _receivers) = create_recorder(11, &config);

    let mut stale = event();
    stale.header.session_generation = 10;
    assert_eq!(
        recorder.record_event(EventPriority::Normal, stale),
        RecordOutcome::StaleGeneration
    );

    let mut future_schema = event();
    future_schema.header.schema_major = EVENT_SCHEMA_MAJOR + 1;
    assert_eq!(
        recorder.record_event(EventPriority::Normal, future_schema),
        RecordOutcome::InvalidEventSchema
    );

    recorder.mark_event_capacity_reached();
    assert_eq!(
        recorder.record_event(EventPriority::Critical, event()),
        RecordOutcome::CapacityReached
    );
    assert!(matches!(
        recorder.record_final_event_for_generation(11, EventPriority::Critical, event()),
        RecordOutcome::Queued { .. }
    ));
    assert!(matches!(
        recorder.record_dictionary(
            EventPriority::Normal,
            DictionaryRecord::public_string(1, "still-allowed").expect("dictionary")
        ),
        RecordOutcome::Queued { sequence: None }
    ));

    recorder.close();
    assert_eq!(
        recorder.record_event(EventPriority::Normal, event()),
        RecordOutcome::Disabled
    );
    let metrics = recorder.metrics();
    assert_eq!(metrics.dropped_stale_generation, 1);
    assert_eq!(metrics.dropped_invalid_schema, 1);
    assert_eq!(metrics.dropped_capacity, 1);
    assert_eq!(metrics.dropped_closed, 1);
    assert_eq!(metrics.critical_enqueued, 0);
    assert_eq!(metrics.final_enqueued, 1);
}

#[test]
fn finalization_buffer_admits_events_when_critical_queue_is_full_and_closed() {
    let config = RecorderConfig::default().with_queue_capacities(1, 1, 1);
    let (recorder, _receivers) = create_recorder(13, &config);

    assert!(matches!(
        recorder.record_event(EventPriority::Critical, event()),
        RecordOutcome::Queued { .. }
    ));
    assert!(matches!(
        recorder.record_final_event_for_generation(13, EventPriority::Critical, event()),
        RecordOutcome::Queued { .. }
    ));
    assert_eq!(recorder.runtime_metrics().critical_depth, 1);
    assert_eq!(recorder.runtime_metrics().finalization_depth, 1);

    recorder.close();
    assert!(matches!(
        recorder.record_final_dictionary(
            EventPriority::Critical,
            DictionaryRecord::public_string(1, "final-after-close").expect("dictionary")
        ),
        RecordOutcome::Queued { sequence: None }
    ));

    let metrics = recorder.metrics();
    assert_eq!(metrics.critical_enqueued, 1);
    assert_eq!(metrics.final_enqueued, 2);
    assert_eq!(metrics.critical_dropped_full, 0);
    assert_eq!(metrics.final_max_depth, 2);
    assert_eq!(recorder.runtime_metrics().finalization_depth, 2);
}

#[test]
fn recorder_config_reserves_enough_space_for_the_capacity_marker() {
    let insufficient = RecorderConfig::default()
        .with_store_limits(SessionStoreLimits::new(1_000, 2_000, 256, 400, 1_000, 10));
    assert!(insufficient.validate().is_err());

    let sufficient = RecorderConfig::default()
        .with_store_limits(SessionStoreLimits::new(1_000, 2_000, 256, 512, 1_000, 10));
    sufficient.validate().expect("valid final event reserve");
}

#[test]
fn recorder_config_rejects_unbounded_batch_allocation() {
    let config = RecorderConfig::default().with_batch_limits(usize::MAX, 1024);
    assert!(config.validate().is_err());
}

#[test]
fn recorder_config_rejects_window_duration_outside_supported_bounds() {
    assert!(
        RecorderConfig::default()
            .with_window_duration(std::time::Duration::from_millis(999))
            .validate()
            .is_err()
    );
    assert!(
        RecorderConfig::default()
            .with_window_duration(std::time::Duration::from_secs(24 * 60 * 60 + 1))
            .validate()
            .is_err()
    );
    RecorderConfig::default()
        .with_window_duration(std::time::Duration::from_secs(30))
        .validate()
        .expect("default window duration remains valid");
}

fn event() -> EventRecord {
    EventRecord::new(EventHeader::new(provider::PRODUCT, 1), vec![1, 2, 3]).expect("test event")
}
