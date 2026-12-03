use std::fs;
use std::fs::OpenOptions;
use std::path::Path;
use std::path::PathBuf;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::Ordering;
use std::time::Duration;
use std::time::Instant;
use std::time::SystemTime;
use std::time::UNIX_EPOCH;

use super::ManifestSessionState;
use super::RecorderStatistics;
use super::SessionConfig;
use super::SessionFinalization;
use super::SessionStore;
use super::SessionStoreLimits;
use super::StoreWriteMode;
use super::StoreWriteOutcome;
use super::generate_session_summary;
use super::read_session;
use crate::ClockCalibration;
use crate::DictionaryRecord;
use crate::EventHeader;
use crate::EventRecord;
use crate::SessionId;
use crate::schema::CHUNK_HEADER_BYTES;
use crate::schema::EVENT_FILE_HEADER_BYTES;
use crate::schema::EVENT_HEADER_BYTES;
use crate::schema::provider;

static NEXT_TEST_ROOT: AtomicU64 = AtomicU64::new(1);

#[test]
fn event_store_rotates_shards_and_summary_reports_final_counts() {
    let root = TestRoot::new("rotation");
    let limits = SessionStoreLimits::new(400, 5_000, 200, 200, 1_000, 10);
    let mut store = create_store(&root, 1, limits);
    let directory = store.directory().to_path_buf();
    for sequence in 1..=3 {
        assert_eq!(
            store
                .write_events(&[event(1, sequence, 100)], StoreWriteMode::Normal)
                .expect("write rotating event"),
            StoreWriteOutcome::Written
        );
    }
    store
        .finish(finalization())
        .expect("finish rotating session");

    let readback = read_session(&directory).expect("read rotating session");
    assert!(readback.complete);
    assert_eq!(readback.event_files.len(), 3);
    assert!(
        readback
            .event_files
            .iter()
            .all(|file| file.events.len() == 1 && !file.truncated_tail)
    );
    let statistics = readback
        .manifest
        .statistics
        .as_ref()
        .expect("final statistics");
    assert_eq!(statistics.events_written, 3);
    assert_eq!(statistics.event_chunks_written, 3);
    let expected_bytes =
        3 * (EVENT_FILE_HEADER_BYTES + CHUNK_HEADER_BYTES + EVENT_HEADER_BYTES + 100);
    assert_eq!(statistics.event_bytes_written, expected_bytes as u64);
    let generated = generate_session_summary(&directory).expect("generate offline summary");
    assert!(generated.contains("events_written=3"));
    assert_eq!(readback.summary.as_deref(), Some(generated.as_str()));
}

#[test]
fn event_store_slides_out_expired_closed_normal_shards() {
    let root = TestRoot::new("sliding-window");
    let limits = SessionStoreLimits::new(400, 5_000, 200, 200, 1_000, 10);
    let clock = ClockCalibration::new(10_000_000, 100, 1_800_000_000_000_000_000);
    let mut store = SessionStore::create(
        root.path(),
        SessionConfig::new(
            "store-sliding-window",
            "store-tests",
            SessionId::from_u128(999),
            99,
            clock.origin_utc_unix_ns,
            clock,
        )
        .with_limits(limits)
        .with_window_duration(Duration::from_secs(1)),
    )
    .expect("create sliding store");
    let directory = store.directory().to_path_buf();

    let mut first = event(99, 1, 100);
    first.header.monotonic_ticks = 1;
    store
        .write_events(&[first], StoreWriteMode::Normal)
        .expect("write first shard");
    let mut second = event(99, 2, 100);
    second.header.monotonic_ticks = 10_000_002;
    store
        .write_events(&[second], StoreWriteMode::Normal)
        .expect("write second shard and evict the expired first shard");
    store.finish(finalization()).expect("finish sliding store");

    assert!(!directory.join("events-0001.bin").exists());
    assert!(directory.join("events-0002.bin").exists());
    let readback = read_session(&directory).expect("read sliding session");
    assert_eq!(readback.manifest.event_files, vec!["events-0002.bin"]);
    assert_eq!(readback.actual_statistics.events_written, 1);
}

#[test]
fn store_captures_a_fixed_incident_snapshot_of_the_current_window() {
    let root = TestRoot::new("incident-snapshot");
    let limits = SessionStoreLimits::new(1_000, 5_000, 200, 200, 1_000, 10);
    let mut store = create_store(&root, 100, limits);
    let directory = store.directory().to_path_buf();
    store
        .write_events(&[event(100, 1, 100)], StoreWriteMode::Normal)
        .expect("write snapshot event");

    let submitted = store
        .snapshot_window(0x55, "pre")
        .expect("submit incident snapshot");
    assert!(submitted, "snapshot job must be queued");
    let snapshot = snapshot_directory(&directory, 0x55, "pre");
    wait_for_snapshot(&snapshot);
    assert!(snapshot.join("events-0001.bin").exists());
    assert!(snapshot.join("dictionary.bin").exists());
    assert!(snapshot.join("snapshot-manifest.json").exists());
    assert!(snapshot.join("summary.txt").exists());
    assert!(snapshot.join("complete.marker").exists());
    assert!(store.snapshot_window(0, "pre").is_err());
}

fn snapshot_directory(directory: &Path, incident_id: u64, phase: &str) -> PathBuf {
    directory
        .join("snapshots")
        .join(format!("incident-{incident_id:016x}-{phase}"))
}

fn wait_for_snapshot(snapshot: &Path) {
    let deadline = Instant::now() + Duration::from_secs(10);
    while Instant::now() < deadline {
        if snapshot.join("complete.marker").exists() {
            return;
        }
        std::thread::sleep(Duration::from_millis(10));
    }
    panic!("snapshot was not completed: {}", snapshot.display());
}

#[test]
fn late_incident_events_do_not_restore_released_window_protection() {
    let root = TestRoot::new("late-incident-window-release");
    let clock = ClockCalibration::new(10_000_000, 100, 1_800_000_000_000_000_000);
    let mut store = SessionStore::create(
        root.path(),
        SessionConfig::new(
            "store-late-incident-window-release",
            "store-tests",
            SessionId::from_u128(1_001),
            101,
            clock.origin_utc_unix_ns,
            clock,
        )
        .with_window_duration(Duration::from_secs(3)),
    )
    .expect("create store");

    let mut protected = event(101, 1, 0);
    protected.header.monotonic_ticks = clock.frequency_hz;
    store
        .write_events(&[protected], StoreWriteMode::ProtectedIncidentReserve)
        .expect("write protected incident event");
    store.release_incident_protection();
    let mut late = event(101, 2, 0);
    late.header.monotonic_ticks = clock.frequency_hz * 2;
    store
        .write_events(&[late], StoreWriteMode::IncidentReserve)
        .expect("write late unprotected incident event");
    let mut normal = event(101, 3, 0);
    normal.header.monotonic_ticks = clock.frequency_hz * 4;
    store
        .write_events(&[normal], StoreWriteMode::Normal)
        .expect("advance window and evict released incident shards");
    let mut newest = event(101, 4, 0);
    newest.header.monotonic_ticks = clock.frequency_hz * 6;
    store
        .write_events(&[newest], StoreWriteMode::Normal)
        .expect("advance window beyond the released incident shards");

    let directory = store.finish(finalization()).expect("finish store");
    let readback = read_session(&directory).expect("read session");
    assert_eq!(
        readback.manifest.event_files,
        vec!["events-0003.bin", "events-0004.bin"]
    );
    assert_eq!(
        readback
            .manifest
            .statistics
            .expect("final statistics")
            .retained_window_ticks,
        clock.frequency_hz * 2
    );
}

#[test]
fn store_reserves_final_event_space_and_bounds_dictionary_growth() {
    let root = TestRoot::new("capacity");
    let limits = SessionStoreLimits::new(1_000, 650, 100, 100, 90, 2);
    let mut store = create_store(&root, 2, limits);
    let directory = store.directory().to_path_buf();

    assert_eq!(
        store
            .write_events(&[event(2, 1, 100)], StoreWriteMode::Normal)
            .expect("first normal event"),
        StoreWriteOutcome::Written
    );
    assert_eq!(
        store
            .write_events(&[event(2, 2, 100)], StoreWriteMode::Normal)
            .expect("normal capacity"),
        StoreWriteOutcome::CapacityReached
    );
    assert_eq!(
        store
            .write_events(&[event(2, 3, 0)], StoreWriteMode::FinalReserve)
            .expect("reserved final event"),
        StoreWriteOutcome::Written
    );

    assert_eq!(
        store
            .write_dictionary(&DictionaryRecord::public_string(1, "a").expect("dictionary"))
            .expect("first dictionary"),
        StoreWriteOutcome::Written
    );
    assert_eq!(
        store
            .write_dictionary(&DictionaryRecord::public_string(2, "b").expect("dictionary"))
            .expect("dictionary capacity"),
        StoreWriteOutcome::CapacityReached
    );
    store
        .finish(finalization())
        .expect("finish capacity session");

    let readback = read_session(&directory).expect("read capacity session");
    let statistics = readback.manifest.statistics.expect("capacity statistics");
    assert!(statistics.event_capacity_reached);
    assert!(statistics.dictionary_capacity_reached);
    assert_eq!(statistics.events_written, 2);
    assert_eq!(statistics.dictionary_records_written, 1);
}

#[test]
fn incomplete_rotated_store_recovers_prior_shards_and_truncated_tail() {
    let root = TestRoot::new("rotated-tail");
    let limits = SessionStoreLimits::new(400, 5_000, 200, 200, 1_000, 10);
    let mut store = create_store(&root, 3, limits);
    let directory = store.directory().to_path_buf();
    store
        .write_events(&[event(3, 1, 100)], StoreWriteMode::Normal)
        .expect("first shard");
    store
        .write_events(&[event(3, 2, 100)], StoreWriteMode::Normal)
        .expect("second shard");
    store.flush().expect("flush incomplete store");
    drop(store);

    let tail = directory.join("events-0002.bin");
    let tail_bytes = fs::metadata(&tail).expect("tail metadata").len();
    OpenOptions::new()
        .write(true)
        .open(&tail)
        .expect("open tail")
        .set_len(tail_bytes - 5)
        .expect("truncate tail");

    let readback = read_session(&directory).expect("recover incomplete rotated session");
    assert!(!readback.complete);
    assert_eq!(readback.manifest.state, ManifestSessionState::Recording);
    assert_eq!(readback.event_files.len(), 2);
    assert_eq!(readback.event_files[0].events.len(), 1);
    assert!(!readback.event_files[0].truncated_tail);
    assert!(readback.event_files[1].truncated_tail);
    assert!(readback.event_files[1].events.is_empty());
    let summary = generate_session_summary(&directory).expect("summarize incomplete session");
    assert!(summary.contains("events_written=1"));
}

#[test]
fn complete_store_rejects_a_missing_final_summary() {
    let root = TestRoot::new("missing-summary");
    let limits = SessionStoreLimits::new(1_000, 5_000, 256, 512, 1_000, 10);
    let store = create_store(&root, 4, limits);
    let directory = store.directory().to_path_buf();
    store.finish(finalization()).expect("finish complete store");
    fs::remove_file(directory.join("summary.txt")).expect("remove final summary");

    let error = read_session(&directory).expect_err("missing summary must invalidate completion");
    assert!(matches!(error, super::StoreError::InvalidManifest(_)));
}

fn create_store(root: &TestRoot, generation: u64, limits: SessionStoreLimits) -> SessionStore {
    let clock = ClockCalibration::new(10_000_000, 100, 1_800_000_000_000_000_000);
    SessionStore::create(
        root.path(),
        SessionConfig::new(
            format!("store-test-{generation}"),
            "store-tests",
            SessionId::from_u128(100 + u128::from(generation)),
            generation,
            clock.origin_utc_unix_ns,
            clock,
        )
        .with_limits(limits),
    )
    .expect("create test store")
}

fn event(generation: u64, sequence: u64, payload_bytes: usize) -> EventRecord {
    let mut header = EventHeader::new(provider::PRODUCT, 1);
    header.session_generation = generation;
    header.sequence = sequence;
    EventRecord::new(header, vec![sequence as u8; payload_bytes]).expect("test event")
}

fn finalization() -> SessionFinalization {
    SessionFinalization {
        providers: Vec::new(),
        recorder: RecorderStatistics::default(),
    }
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
            "yddr-store-{label}-{}-{now}-{sequence}",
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
            assert_eq!(error.kind(), std::io::ErrorKind::NotFound);
        }
    }
}
