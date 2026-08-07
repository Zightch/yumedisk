use std::fs;
use std::path::Path;
use std::path::PathBuf;
use std::sync::Arc;
use std::sync::Barrier;
use std::sync::Condvar;
use std::sync::Mutex;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::AtomicUsize;
use std::sync::atomic::Ordering;
use std::thread;
use std::time::Duration;
use std::time::Instant;
use std::time::SystemTime;
use std::time::UNIX_EPOCH;

use super::DiagnosticFailureStage;
use super::DiagnosticHub;
use super::DiagnosticManagerConfig;
use super::DiagnosticProvider;
use super::DiagnosticProviderAvailability;
use super::DiagnosticProviderState;
use super::DiagnosticSessionHandle;
use super::DiagnosticSessionManager;
use super::DiagnosticState;
use super::EventPriority;
use super::ProviderError;
use super::ProviderSession;
use super::RecordOutcome;
use super::RecorderConfig;
use super::SessionControlError;
use crate::DictionaryRecord;
use crate::EventHeader;
use crate::EventRecord;
use crate::SessionStoreLimits;
use crate::read_session;
use crate::schema::provider;

mod incident;
mod product;

static NEXT_TEST_ROOT: AtomicU64 = AtomicU64::new(1);

#[test]
fn existing_hub_reference_tracks_dynamic_sessions_and_rejects_old_generation() {
    let root = TestRoot::new("dynamic-hub");
    let hub = Arc::new(DiagnosticHub::new());
    let provider = Arc::new(ProbeProvider::new("probe"));
    let manager = isolated_manager(
        &root,
        vec![provider.clone() as Arc<dyn DiagnosticProvider>],
        Arc::clone(&hub),
        Duration::from_secs(1),
    );

    assert!(hub.try_enter().is_none());
    let first = manager.start().expect("start first session");
    assert_eq!(hub.active_generation(), Some(first.generation));
    let lease = hub.try_enter().expect("enter active session");
    assert_eq!(lease.generation(), first.generation);
    drop(lease);

    let old_handle = provider.latest_handle();
    assert_eq!(
        old_handle
            .try_enter()
            .expect("provider handle enters active session")
            .generation(),
        first.generation
    );
    manager.stop().expect("stop first session");
    assert!(old_handle.try_enter().is_none());
    assert!(hub.try_enter().is_none());

    let second = manager.start().expect("start second session");
    assert!(second.generation > first.generation);
    assert!(hub.try_enter_generation(first.generation).is_none());
    assert_eq!(
        hub.try_enter_generation(second.generation)
            .expect("enter current generation")
            .generation(),
        second.generation
    );
    assert!(old_handle.try_enter().is_none());
    manager.stop().expect("stop second session");
}

#[test]
fn concurrent_start_calls_create_exactly_one_session() {
    let root = TestRoot::new("concurrent-start");
    let hub = Arc::new(DiagnosticHub::new());
    let provider = Arc::new(ProbeProvider::new("probe"));
    let manager = Arc::new(isolated_manager(
        &root,
        vec![provider.clone() as Arc<dyn DiagnosticProvider>],
        hub,
        Duration::from_secs(2),
    ));
    let barrier = Arc::new(Barrier::new(9));
    let mut workers = Vec::new();
    for _ in 0..8 {
        let manager = Arc::clone(&manager);
        let barrier = Arc::clone(&barrier);
        workers.push(thread::spawn(move || {
            barrier.wait();
            manager.start().expect("concurrent start")
        }));
    }
    barrier.wait();

    let sessions: Vec<_> = workers
        .into_iter()
        .map(|worker| worker.join().expect("start worker"))
        .collect();
    assert!(sessions.iter().all(|session| session == &sessions[0]));
    assert_eq!(provider.starts.load(Ordering::Acquire), 1);
    assert_eq!(directory_count(root.path()), 1);
    manager.stop().expect("stop concurrent session");
}

#[test]
fn stop_waits_for_an_in_progress_start_then_closes_the_session() {
    let root = TestRoot::new("start-stop-race");
    let hub = Arc::new(DiagnosticHub::new());
    let provider = Arc::new(BlockingStartProvider::new());
    let manager = Arc::new(isolated_manager(
        &root,
        vec![provider.clone() as Arc<dyn DiagnosticProvider>],
        hub,
        Duration::from_secs(2),
    ));

    let start_manager = Arc::clone(&manager);
    let starter = thread::spawn(move || start_manager.start());
    provider.wait_until_entered();
    let stop_manager = Arc::clone(&manager);
    let stopper = thread::spawn(move || stop_manager.stop());
    provider.release_start();

    starter
        .join()
        .expect("start thread")
        .expect("start session");
    let stopped = stopper.join().expect("stop thread").expect("stop session");
    assert_eq!(stopped.state, DiagnosticState::Stopped);
    assert_eq!(provider.stops.load(Ordering::Acquire), 1);
}

#[test]
fn held_recorder_lease_leaves_session_incomplete_until_retry() {
    let root = TestRoot::new("lease-timeout");
    let hub = Arc::new(DiagnosticHub::new());
    let manager = isolated_manager(
        &root,
        Vec::new(),
        Arc::clone(&hub),
        Duration::from_millis(250),
    );
    let info = manager.start().expect("start session");
    let lease = hub.try_enter().expect("hold active lease");

    let failure = manager.stop().expect_err("lease must delay stop");
    assert_failure_stage(failure, DiagnosticFailureStage::RecorderDrain);
    assert_eq!(manager.status().state, DiagnosticState::Failed);
    assert!(manager.cleanup_required());
    assert_eq!(
        lease.record_event(EventPriority::Normal, product_event(8)),
        RecordOutcome::Disabled
    );
    assert!(
        !read_session(&info.directory)
            .expect("read incomplete session")
            .complete
    );

    drop(lease);
    let stopped = manager.stop().expect("retry stop after lease release");
    assert_eq!(stopped.state, DiagnosticState::Stopped);
    assert!(!manager.cleanup_required());
    assert!(
        read_session(&info.directory)
            .expect("read complete session")
            .complete
    );
}

#[test]
fn provider_start_failure_rolls_back_every_invoked_provider() {
    let root = TestRoot::new("start-rollback");
    let hub = Arc::new(DiagnosticHub::new());
    let first = Arc::new(ProbeProvider::new("first"));
    let second = Arc::new(ProbeProvider::new("second"));
    second.fail_starts.store(1, Ordering::Release);
    let manager = isolated_manager(
        &root,
        vec![
            first.clone() as Arc<dyn DiagnosticProvider>,
            second.clone() as Arc<dyn DiagnosticProvider>,
        ],
        Arc::clone(&hub),
        Duration::from_secs(1),
    );

    let failure = manager.start().expect_err("second provider must fail");
    assert_failure_stage(failure, DiagnosticFailureStage::ProviderStart);
    let failed_status = manager.status();
    let first_status = failed_status
        .providers
        .iter()
        .find(|provider| provider.name == "first")
        .expect("first provider status");
    let second_status = failed_status
        .providers
        .iter()
        .find(|provider| provider.name == "second")
        .expect("second provider status");
    assert_eq!(first_status.state, DiagnosticProviderState::Stopped);
    assert_eq!(second_status.state, DiagnosticProviderState::Failed);
    assert!(
        second_status
            .last_error
            .as_deref()
            .is_some_and(|error| error.contains("configured start failure"))
    );
    let failed_info = failed_status.session.expect("failed session info");
    assert_eq!(first.starts.load(Ordering::Acquire), 1);
    assert_eq!(second.starts.load(Ordering::Acquire), 1);
    assert_eq!(first.stops.load(Ordering::Acquire), 1);
    assert_eq!(second.stops.load(Ordering::Acquire), 1);
    assert!(hub.try_enter().is_none());
    assert!(
        !read_session(&failed_info.directory)
            .expect("read rolled back session")
            .complete
    );

    let retry = manager.start().expect("retry after complete rollback");
    assert!(retry.generation > failed_info.generation);
    manager.stop().expect("stop retried session");
}

#[test]
fn unavailable_provider_does_not_block_or_fake_a_running_session() {
    let root = TestRoot::new("provider-unavailable");
    let hub = Arc::new(DiagnosticHub::new());
    let provider = Arc::new(UnavailableProvider::default());
    let manager = isolated_manager(
        &root,
        vec![provider.clone() as Arc<dyn DiagnosticProvider>],
        hub,
        Duration::from_secs(1),
    );

    assert_eq!(
        manager
            .status()
            .providers
            .iter()
            .find(|provider| provider.name == "optional")
            .expect("optional provider status")
            .state,
        DiagnosticProviderState::Unavailable
    );
    let info = manager.start().expect("unavailable provider is optional");
    let running = manager.status();
    assert_eq!(running.state, DiagnosticState::Running);
    assert_eq!(
        running
            .providers
            .iter()
            .find(|provider| provider.name == "optional")
            .expect("optional running status")
            .state,
        DiagnosticProviderState::Unavailable
    );
    assert_eq!(provider.starts.load(Ordering::Acquire), 0);

    manager
        .stop()
        .expect("stop session without optional provider");
    assert_eq!(provider.stops.load(Ordering::Acquire), 0);
    let readback = read_session(&info.directory).expect("read complete unavailable session");
    assert!(readback.complete);
    let optional = readback
        .manifest
        .providers
        .iter()
        .find(|provider| provider.name == "optional")
        .expect("optional manifest provider");
    assert_eq!(optional.state, "unavailable");
    assert_eq!(optional.last_error, None);
}

#[test]
fn failed_provider_stop_blocks_new_session_until_cleanup_retry() {
    let root = TestRoot::new("stop-retry");
    let hub = Arc::new(DiagnosticHub::new());
    let provider = Arc::new(ProbeProvider::new("probe"));
    provider.fail_stops.store(1, Ordering::Release);
    let manager = isolated_manager(
        &root,
        vec![provider.clone() as Arc<dyn DiagnosticProvider>],
        hub,
        Duration::from_secs(1),
    );
    let info = manager.start().expect("start session");

    let failure = manager.stop().expect_err("first provider stop must fail");
    assert_failure_stage(failure, DiagnosticFailureStage::ProviderStop);
    assert!(matches!(
        manager.start(),
        Err(SessionControlError::CleanupRequired)
    ));
    assert!(
        !read_session(&info.directory)
            .expect("read incomplete session")
            .complete
    );

    manager.stop().expect("retry provider cleanup");
    assert!(
        read_session(&info.directory)
            .expect("read complete session")
            .complete
    );
    assert_eq!(provider.stops.load(Ordering::Acquire), 2);
}

#[test]
fn failed_provider_stop_can_record_final_events_again_after_recorder_close() {
    let root = TestRoot::new("stop-final-retry");
    let hub = Arc::new(DiagnosticHub::new());
    let provider = Arc::new(StopRecordingProvider::new_final_with_stop_failure());
    let manager = isolated_manager(
        &root,
        vec![provider.clone() as Arc<dyn DiagnosticProvider>],
        hub,
        Duration::from_secs(1),
    );
    let info = manager.start().expect("start final retry session");

    let failure = manager
        .stop()
        .expect_err("first provider stop must fail after recording final event");
    assert_failure_stage(failure, DiagnosticFailureStage::ProviderStop);
    assert!(manager.cleanup_required());
    assert!(matches!(
        provider.outcome(),
        Some(RecordOutcome::Queued { .. })
    ));

    manager
        .stop()
        .expect("retry provider cleanup and finalization");
    let readback = read_session(&info.directory).expect("read final retry session");
    assert!(readback.complete);
    let statistics = readback
        .manifest
        .statistics
        .as_ref()
        .expect("final retry statistics");
    assert!(statistics.recorder.final_enqueued >= 2);
    let final_events = readback
        .event_files
        .iter()
        .flat_map(|file| file.events.iter())
        .filter(|event| event.header.provider_id == provider::PRODUCT && event.payload.len() == 16)
        .count();
    assert_eq!(final_events, 2);
}

#[test]
fn stop_with_cleanup_retry_hides_a_transient_provider_stop_failure() {
    let root = TestRoot::new("stop-auto-retry");
    let hub = Arc::new(DiagnosticHub::new());
    let provider = Arc::new(ProbeProvider::new("probe"));
    provider.fail_stops.store(1, Ordering::Release);
    let manager = isolated_manager(
        &root,
        vec![provider.clone() as Arc<dyn DiagnosticProvider>],
        hub,
        Duration::from_secs(1),
    );
    let info = manager.start().expect("start automatic retry session");

    let status = manager
        .stop_with_cleanup_retry()
        .expect("automatic cleanup retry");
    assert_eq!(status.state, DiagnosticState::Stopped);
    assert!(!manager.cleanup_required());
    assert_eq!(provider.stops.load(Ordering::Acquire), 2);
    assert!(
        read_session(&info.directory)
            .expect("read automatic retry session")
            .complete
    );
}

#[test]
fn shutdown_stops_finishes_and_permanently_disables_the_manager() {
    let root = TestRoot::new("shutdown");
    let hub = Arc::new(DiagnosticHub::new());
    let provider = Arc::new(ProbeProvider::new("probe"));
    let manager = isolated_manager(
        &root,
        vec![provider.clone() as Arc<dyn DiagnosticProvider>],
        hub,
        Duration::from_secs(1),
    );
    let info = manager.start().expect("start session");

    let status = manager.shutdown().expect("shutdown manager");
    assert_eq!(status.state, DiagnosticState::Stopped);
    assert!(status.shutdown_requested);
    assert_eq!(
        status
            .providers
            .iter()
            .find(|provider| provider.name == "probe")
            .expect("probe shutdown status")
            .state,
        DiagnosticProviderState::Shutdown
    );
    assert_eq!(provider.stops.load(Ordering::Acquire), 1);
    assert_eq!(provider.shutdowns.load(Ordering::Acquire), 1);
    assert!(
        read_session(&info.directory)
            .expect("read shutdown session")
            .complete
    );
    assert!(matches!(
        manager.start(),
        Err(SessionControlError::ShuttingDown)
    ));
}

#[test]
fn shutdown_can_finalize_after_provider_stop_fails_but_provider_shutdown_succeeds() {
    let root = TestRoot::new("shutdown-stop-recovery");
    let hub = Arc::new(DiagnosticHub::new());
    let provider = Arc::new(ProbeProvider::new("probe"));
    provider.fail_stops.store(1, Ordering::Release);
    let manager = isolated_manager(
        &root,
        vec![provider.clone() as Arc<dyn DiagnosticProvider>],
        hub,
        Duration::from_secs(1),
    );
    let info = manager.start().expect("start session");

    let status = manager.shutdown().expect("shutdown recovers failed stop");
    assert_eq!(status.state, DiagnosticState::Stopped);
    assert_eq!(
        status
            .providers
            .iter()
            .find(|provider| provider.name == "probe")
            .expect("probe recovered shutdown status")
            .state,
        DiagnosticProviderState::Shutdown
    );
    assert_eq!(provider.stops.load(Ordering::Acquire), 1);
    assert_eq!(provider.shutdowns.load(Ordering::Acquire), 1);
    assert!(
        read_session(&info.directory)
            .expect("read recovered shutdown session")
            .complete
    );
}

#[test]
fn hub_events_and_dictionaries_are_drained_by_the_collector() {
    let root = TestRoot::new("collector-flow");
    let hub = Arc::new(DiagnosticHub::new());
    let provider_probe = Arc::new(ProbeProvider::new("probe"));
    let recorder = RecorderConfig::default()
        .with_queue_capacities(64, 16, 16)
        .with_batch_limits(16, 16 * 1024);
    let manager = isolated_manager_with_recorder(
        &root,
        vec![provider_probe as Arc<dyn DiagnosticProvider>],
        Arc::clone(&hub),
        Duration::from_secs(1),
        recorder,
    );
    let info = manager.start().expect("start collector session");

    assert!(matches!(
        hub.record_event(EventPriority::Normal, product_event(32)),
        RecordOutcome::Queued { sequence: Some(_) }
    ));
    assert!(matches!(
        hub.record_event(EventPriority::Critical, product_event(16)),
        RecordOutcome::Queued { sequence: Some(_) }
    ));
    let dictionary =
        DictionaryRecord::public_string(1, "public-provider-name").expect("public dictionary");
    assert!(matches!(
        hub.record_dictionary(EventPriority::Normal, dictionary.clone()),
        RecordOutcome::Queued { sequence: None }
    ));
    assert!(matches!(
        hub.record_dictionary(EventPriority::Normal, dictionary),
        RecordOutcome::Queued { sequence: None }
    ));
    assert_eq!(
        hub.record_event_for_generation(
            info.generation + 1,
            EventPriority::Normal,
            product_event(8)
        ),
        RecordOutcome::StaleGeneration
    );
    assert_eq!(
        hub.record_event_for_generation(0, EventPriority::Normal, product_event(8)),
        RecordOutcome::StaleGeneration
    );
    let mut pre_stamped = product_event(8);
    pre_stamped.header.session_generation = info.generation;
    assert_eq!(
        hub.record_event_for_generation(info.generation + 1, EventPriority::Normal, pre_stamped),
        RecordOutcome::StaleGeneration
    );

    let status = manager.stop().expect("stop collector session");
    assert_eq!(status.state, DiagnosticState::Stopped);
    let readback = read_session(&info.directory).expect("read collector session");
    let events: Vec<_> = readback
        .event_files
        .iter()
        .flat_map(|file| file.events.iter())
        .collect();
    let admitted_events: Vec<_> = events
        .iter()
        .copied()
        .filter(|event| event.header.snapshot_id == 0)
        .collect();
    assert_eq!(admitted_events.len(), 2);
    assert!(
        events
            .iter()
            .all(|event| event.header.session_generation == info.generation)
    );
    assert_ne!(
        admitted_events[0].header.sequence,
        admitted_events[1].header.sequence
    );
    assert_eq!(readback.dictionary.records.len(), 1);
    let statistics = readback.manifest.statistics.expect("collector statistics");
    assert_eq!(statistics.recorder.dropped_stale_generation, 3);
    assert_eq!(
        readback
            .manifest
            .providers
            .iter()
            .find(|provider| provider.name == "probe")
            .expect("probe manifest provider")
            .state,
        "stopped"
    );
}

#[test]
fn collector_rotates_files_and_stop_drains_every_admitted_event() {
    let root = TestRoot::new("collector-rotation");
    let hub = Arc::new(DiagnosticHub::new());
    let recorder = RecorderConfig::default()
        .with_queue_capacities(64, 8, 8)
        .with_batch_limits(1, 1024)
        .with_store_limits(SessionStoreLimits::new(400, 10_000, 512, 512, 1_000, 10));
    let manager = isolated_manager_with_recorder(
        &root,
        Vec::new(),
        Arc::clone(&hub),
        Duration::from_secs(1),
        recorder,
    );
    let info = manager.start().expect("start rotating collector");
    for _ in 0..3 {
        assert!(matches!(
            hub.record_event(EventPriority::Normal, product_event(100)),
            RecordOutcome::Queued { .. }
        ));
    }
    manager.stop().expect("stop rotating collector");

    let readback = read_session(&info.directory).expect("read rotating collector");
    assert_eq!(readback.event_files.len(), 3);
    assert_eq!(
        readback
            .event_files
            .iter()
            .map(|file| file.events.len())
            .sum::<usize>(),
        3
    );
}

#[test]
fn collector_capacity_keeps_a_final_marker_event_and_reports_drops() {
    let root = TestRoot::new("collector-capacity");
    let hub = Arc::new(DiagnosticHub::new());
    let recorder = RecorderConfig::default()
        .with_queue_capacities(16, 4, 4)
        .with_batch_limits(1, 1024)
        .with_store_limits(SessionStoreLimits::new(1_000, 1_400, 400, 512, 1_000, 10));
    let manager = isolated_manager_with_recorder(
        &root,
        Vec::new(),
        Arc::clone(&hub),
        Duration::from_secs(1),
        recorder,
    );
    let info = manager.start().expect("start capacity collector");
    for _ in 0..3 {
        let outcome = hub.record_event(EventPriority::Normal, product_event(100));
        assert!(matches!(
            outcome,
            RecordOutcome::Queued { .. } | RecordOutcome::CapacityReached
        ));
    }
    manager.stop().expect("stop capacity collector");

    let readback = read_session(&info.directory).expect("read capacity collector");
    let statistics = readback.manifest.statistics.expect("capacity statistics");
    assert!(statistics.event_capacity_reached);
    assert!(statistics.recorder.dropped_capacity >= 2);
    let events: Vec<_> = readback
        .event_files
        .iter()
        .flat_map(|file| file.events.iter())
        .collect();
    assert_eq!(events.len(), 2);
    assert!(
        events
            .iter()
            .any(|event| event.header.provider_id == provider::CORE)
    );
    assert!(
        readback
            .summary
            .as_deref()
            .expect("capacity summary")
            .contains("event_capacity_reached=true")
    );
}

#[test]
fn provider_final_events_survive_normal_event_capacity() {
    let root = TestRoot::new("provider-final-capacity");
    let hub = Arc::new(DiagnosticHub::new());
    let stop_provider = Arc::new(StopRecordingProvider::new_final());
    let recorder = RecorderConfig::default()
        .with_queue_capacities(16, 8, 8)
        .with_batch_limits(1, 1024)
        .with_store_limits(SessionStoreLimits::new(1_000, 1_600, 400, 768, 1_000, 10));
    let manager = isolated_manager_with_recorder(
        &root,
        vec![stop_provider.clone() as Arc<dyn DiagnosticProvider>],
        Arc::clone(&hub),
        Duration::from_secs(1),
        recorder,
    );
    let info = manager.start().expect("start final-reserve session");
    for _ in 0..3 {
        let outcome = hub.record_event(EventPriority::Normal, product_event(100));
        assert!(matches!(
            outcome,
            RecordOutcome::Queued { .. } | RecordOutcome::CapacityReached
        ));
    }

    manager.stop().expect("stop final-reserve session");
    assert!(matches!(
        stop_provider.outcome(),
        Some(RecordOutcome::Queued { .. })
    ));
    let readback = read_session(&info.directory).expect("read final-reserve session");
    assert!(readback.complete);
    assert!(
        readback
            .manifest
            .statistics
            .as_ref()
            .expect("final-reserve statistics")
            .event_capacity_reached
    );
    assert!(
        readback
            .event_files
            .iter()
            .flat_map(|file| &file.events)
            .any(|event| {
                event.header.provider_id == provider::PRODUCT && event.payload.len() == 16
            })
    );
}

#[test]
fn conflicting_dictionary_ids_across_kinds_fail_the_collector_without_complete_marker() {
    let root = TestRoot::new("dictionary-conflict");
    let hub = Arc::new(DiagnosticHub::new());
    let manager = isolated_manager(&root, Vec::new(), Arc::clone(&hub), Duration::from_secs(1));
    let info = manager.start().expect("start dictionary conflict session");
    assert!(matches!(
        hub.record_dictionary(
            EventPriority::Normal,
            DictionaryRecord::public_string(1, "first").expect("first dictionary")
        ),
        RecordOutcome::Queued { .. }
    ));
    assert!(matches!(
        hub.record_dictionary(
            EventPriority::Normal,
            DictionaryRecord::stack(1, &[0x1234]).expect("second dictionary")
        ),
        RecordOutcome::Queued { .. }
    ));

    let failure = manager
        .stop()
        .expect_err("dictionary conflict must fail stop");
    assert_failure_stage(failure, DiagnosticFailureStage::CollectorStop);
    let readback = read_session(&info.directory).expect("read failed dictionary session");
    assert!(!readback.complete);
}

#[test]
fn final_store_failure_is_reported_separately_from_collector_drain_failure() {
    let root = TestRoot::new("store-finish-failure");
    let hub = Arc::new(DiagnosticHub::new());
    let manager = isolated_manager(&root, Vec::new(), Arc::clone(&hub), Duration::from_secs(1));
    let info = manager.start().expect("start store failure session");
    fs::write(info.directory.join("summary.txt"), b"collision").expect("create summary collision");

    let failure = manager
        .stop()
        .expect_err("summary collision must fail stop");
    assert_failure_stage(failure, DiagnosticFailureStage::StoreFinish);
    let readback = read_session(&info.directory).expect("read incomplete store failure session");
    assert!(!readback.complete);
}

#[test]
fn provider_session_recorder_drains_events_after_hub_admission_closes() {
    let root = TestRoot::new("provider-stop-drain");
    let hub = Arc::new(DiagnosticHub::new());
    let provider = Arc::new(StopRecordingProvider::new());
    let manager = isolated_manager(
        &root,
        vec![provider.clone() as Arc<dyn DiagnosticProvider>],
        hub,
        Duration::from_secs(1),
    );
    let info = manager.start().expect("start provider stop drain session");

    manager.stop().expect("stop provider drain session");
    assert!(matches!(
        provider.outcome(),
        Some(RecordOutcome::Queued { .. })
    ));
    let readback = read_session(&info.directory).expect("read provider drain session");
    let events: Vec<_> = readback
        .event_files
        .iter()
        .flat_map(|file| file.events.iter())
        .filter(|event| event.header.provider_id == provider::PRODUCT)
        .collect();
    let provider_event = events
        .iter()
        .find(|event| event.header.snapshot_id == 0)
        .expect("provider stop event");
    assert_eq!(provider_event.header.session_generation, info.generation);
}

#[test]
fn concurrent_record_and_stop_persists_every_successfully_admitted_event() {
    let root = TestRoot::new("record-stop-race");
    let hub = Arc::new(DiagnosticHub::new());
    let recorder = RecorderConfig::default()
        .with_queue_capacities(8_192, 256, 512)
        .with_batch_limits(128, 128 * 1024);
    let manager = isolated_manager_with_recorder(
        &root,
        Vec::new(),
        Arc::clone(&hub),
        Duration::from_secs(2),
        recorder,
    );
    let info = manager.start().expect("start record-stop race");
    let barrier = Arc::new(Barrier::new(5));
    let admitted = Arc::new(AtomicUsize::new(0));
    let mut workers = Vec::new();
    for _ in 0..4 {
        let hub = Arc::clone(&hub);
        let barrier = Arc::clone(&barrier);
        let admitted = Arc::clone(&admitted);
        workers.push(thread::spawn(move || {
            barrier.wait();
            for _ in 0..1_000 {
                match hub.record_event(EventPriority::Normal, product_event(8)) {
                    RecordOutcome::Queued { .. } => {
                        admitted.fetch_add(1, Ordering::Relaxed);
                    }
                    RecordOutcome::QueueFull => {}
                    RecordOutcome::Disabled => break,
                    outcome => panic!("unexpected record outcome during stop race: {outcome:?}"),
                }
            }
        }));
    }
    barrier.wait();
    thread::sleep(Duration::from_millis(2));
    let stopped = manager.stop().expect("stop while producers are recording");
    for worker in workers {
        worker.join().expect("record worker");
    }
    assert_eq!(
        hub.record_event(EventPriority::Normal, product_event(8)),
        RecordOutcome::Disabled
    );

    let readback = read_session(&info.directory).expect("read record-stop race");
    let persisted: usize = readback
        .event_files
        .iter()
        .map(|file| {
            file.events
                .iter()
                .filter(|event| event.header.snapshot_id == 0)
                .count()
        })
        .sum();
    let admitted = admitted.load(Ordering::Acquire);
    assert_eq!(persisted, admitted);
    let metrics = stopped.recorder.expect("stopped recorder metrics");
    assert_eq!(metrics.normal_enqueued, admitted as u64);
    assert!(metrics.normal_max_depth <= 8_192);
    if admitted > 0 {
        assert!(metrics.normal_max_depth >= 1);
    }
}

fn isolated_manager(
    root: &TestRoot,
    providers: Vec<Arc<dyn DiagnosticProvider>>,
    hub: Arc<DiagnosticHub>,
    timeout: Duration,
) -> DiagnosticSessionManager {
    isolated_manager_with_recorder(root, providers, hub, timeout, RecorderConfig::default())
}

fn isolated_manager_with_recorder(
    root: &TestRoot,
    providers: Vec<Arc<dyn DiagnosticProvider>>,
    hub: Arc<DiagnosticHub>,
    timeout: Duration,
    recorder: RecorderConfig,
) -> DiagnosticSessionManager {
    DiagnosticSessionManager::isolated(
        DiagnosticManagerConfig::new(root.path(), "runtime-tests")
            .with_lifecycle_timeout(timeout)
            .with_recorder_config(recorder),
        providers,
        hub,
    )
    .expect("build isolated manager")
}

fn product_event(payload_bytes: usize) -> EventRecord {
    EventRecord::new(
        EventHeader::new(provider::PRODUCT, 1),
        vec![7; payload_bytes],
    )
    .expect("product event")
}

fn assert_failure_stage(error: SessionControlError, expected: DiagnosticFailureStage) {
    match error {
        SessionControlError::Failed(failure) => assert_eq!(failure.stage, expected),
        other => panic!("expected YDDR lifecycle failure, got {other:?}"),
    }
}

struct ProbeProvider {
    name: &'static str,
    starts: AtomicUsize,
    stops: AtomicUsize,
    shutdowns: AtomicUsize,
    fail_starts: AtomicUsize,
    fail_stops: AtomicUsize,
    sessions: Mutex<Vec<ProviderSession>>,
}

#[derive(Default)]
struct UnavailableProvider {
    starts: AtomicUsize,
    stops: AtomicUsize,
}

impl DiagnosticProvider for UnavailableProvider {
    fn name(&self) -> &'static str {
        "optional"
    }

    fn availability(&self) -> DiagnosticProviderAvailability {
        DiagnosticProviderAvailability::Unavailable
    }

    fn start(&self, _session: ProviderSession, _deadline: Instant) -> Result<(), ProviderError> {
        self.starts.fetch_add(1, Ordering::AcqRel);
        Ok(())
    }

    fn stop(&self, _deadline: Instant) -> Result<(), ProviderError> {
        self.stops.fetch_add(1, Ordering::AcqRel);
        Ok(())
    }
}

impl ProbeProvider {
    fn new(name: &'static str) -> Self {
        Self {
            name,
            starts: AtomicUsize::new(0),
            stops: AtomicUsize::new(0),
            shutdowns: AtomicUsize::new(0),
            fail_starts: AtomicUsize::new(0),
            fail_stops: AtomicUsize::new(0),
            sessions: Mutex::new(Vec::new()),
        }
    }

    fn latest_handle(&self) -> DiagnosticSessionHandle {
        self.sessions
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
            .last()
            .expect("provider session")
            .handle()
    }
}

impl DiagnosticProvider for ProbeProvider {
    fn name(&self) -> &'static str {
        self.name
    }

    fn start(&self, session: ProviderSession, _deadline: Instant) -> Result<(), ProviderError> {
        self.starts.fetch_add(1, Ordering::AcqRel);
        self.sessions
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
            .push(session);
        if consume_failure(&self.fail_starts) {
            return Err(ProviderError::new("configured start failure"));
        }
        Ok(())
    }

    fn stop(&self, _deadline: Instant) -> Result<(), ProviderError> {
        self.stops.fetch_add(1, Ordering::AcqRel);
        if consume_failure(&self.fail_stops) {
            return Err(ProviderError::new("configured stop failure"));
        }
        Ok(())
    }

    fn shutdown(&self, _deadline: Instant) -> Result<(), ProviderError> {
        self.shutdowns.fetch_add(1, Ordering::AcqRel);
        Ok(())
    }
}

struct BlockingStartProvider {
    entered: (Mutex<bool>, Condvar),
    released: (Mutex<bool>, Condvar),
    stops: AtomicUsize,
}

struct StopRecordingProvider {
    session: Mutex<Option<ProviderSession>>,
    outcome: Mutex<Option<RecordOutcome>>,
    final_reserve: bool,
    fail_stops: AtomicUsize,
}

impl StopRecordingProvider {
    fn new() -> Self {
        Self {
            session: Mutex::new(None),
            outcome: Mutex::new(None),
            final_reserve: false,
            fail_stops: AtomicUsize::new(0),
        }
    }

    fn new_final() -> Self {
        Self {
            session: Mutex::new(None),
            outcome: Mutex::new(None),
            final_reserve: true,
            fail_stops: AtomicUsize::new(0),
        }
    }

    fn new_final_with_stop_failure() -> Self {
        Self {
            session: Mutex::new(None),
            outcome: Mutex::new(None),
            final_reserve: true,
            fail_stops: AtomicUsize::new(1),
        }
    }

    fn outcome(&self) -> Option<RecordOutcome> {
        *self
            .outcome
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
    }
}

impl DiagnosticProvider for StopRecordingProvider {
    fn name(&self) -> &'static str {
        "stop-recorder"
    }

    fn start(&self, session: ProviderSession, _deadline: Instant) -> Result<(), ProviderError> {
        *self
            .session
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner) = Some(session);
        Ok(())
    }

    fn stop(&self, _deadline: Instant) -> Result<(), ProviderError> {
        let session = self
            .session
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
            .clone()
            .expect("provider session");
        let outcome = if self.final_reserve {
            session.record_final_event(EventPriority::Critical, product_event(16))
        } else {
            session.record_event(EventPriority::Critical, product_event(16))
        };
        *self
            .outcome
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner) = Some(outcome);
        if consume_failure(&self.fail_stops) {
            return Err(ProviderError::new("configured stop failure"));
        }
        Ok(())
    }
}

impl BlockingStartProvider {
    fn new() -> Self {
        Self {
            entered: (Mutex::new(false), Condvar::new()),
            released: (Mutex::new(false), Condvar::new()),
            stops: AtomicUsize::new(0),
        }
    }

    fn wait_until_entered(&self) {
        let (lock, changed) = &self.entered;
        let mut entered = lock
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        while !*entered {
            entered = changed
                .wait(entered)
                .unwrap_or_else(std::sync::PoisonError::into_inner);
        }
    }

    fn release_start(&self) {
        let (lock, changed) = &self.released;
        *lock
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner) = true;
        changed.notify_all();
    }
}

impl DiagnosticProvider for BlockingStartProvider {
    fn name(&self) -> &'static str {
        "blocking"
    }

    fn start(&self, _session: ProviderSession, deadline: Instant) -> Result<(), ProviderError> {
        let (entered_lock, entered_changed) = &self.entered;
        *entered_lock
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner) = true;
        entered_changed.notify_all();

        let (release_lock, release_changed) = &self.released;
        let mut released = release_lock
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        while !*released {
            let now = Instant::now();
            if now >= deadline {
                return Err(ProviderError::new("start release deadline expired"));
            }
            let (next_released, timeout) = release_changed
                .wait_timeout(released, deadline.saturating_duration_since(now))
                .unwrap_or_else(std::sync::PoisonError::into_inner);
            released = next_released;
            if timeout.timed_out() && !*released {
                return Err(ProviderError::new("start release deadline expired"));
            }
        }
        Ok(())
    }

    fn stop(&self, _deadline: Instant) -> Result<(), ProviderError> {
        self.stops.fetch_add(1, Ordering::AcqRel);
        Ok(())
    }
}

fn consume_failure(counter: &AtomicUsize) -> bool {
    counter
        .fetch_update(Ordering::AcqRel, Ordering::Acquire, |current| {
            current.checked_sub(1)
        })
        .is_ok()
}

fn directory_count(root: &Path) -> usize {
    let entries: Vec<_> = fs::read_dir(root)
        .expect("read test log root")
        .collect::<Result<_, _>>()
        .expect("read test session directories");
    entries.len()
}

struct TestRoot(PathBuf);

impl TestRoot {
    fn new(label: &str) -> Self {
        let sequence = NEXT_TEST_ROOT.fetch_add(1, Ordering::Relaxed);
        let now = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .expect("test clock")
            .as_nanos();
        Self(std::env::temp_dir().join(format!(
            "yddr-runtime-{label}-{}-{now}-{sequence}",
            std::process::id()
        )))
    }

    fn path(&self) -> &Path {
        &self.0
    }
}

impl Drop for TestRoot {
    fn drop(&mut self) {
        if let Err(error) = fs::remove_dir_all(&self.0) {
            assert_eq!(
                error.kind(),
                std::io::ErrorKind::NotFound,
                "remove YDDR test root {}: {error}",
                self.0.display()
            );
        }
    }
}
