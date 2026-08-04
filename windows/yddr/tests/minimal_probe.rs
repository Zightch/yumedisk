use std::fs;
use std::path::PathBuf;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::Ordering;
use std::time::SystemTime;
use std::time::UNIX_EPOCH;

use yddr::ClockCalibration;
use yddr::DictionaryRecord;
use yddr::EventHeader;
use yddr::EventRecord;
use yddr::RecorderStatistics;
use yddr::SessionConfig;
use yddr::SessionFinalization;
use yddr::SessionId;
use yddr::SessionStore;
use yddr::StoreWriteMode;
use yddr::StoreWriteOutcome;
use yddr::read_session;
use yddr::schema::provider;

static NEXT_TEST_DIRECTORY: AtomicU64 = AtomicU64::new(1);

#[test]
fn minimal_probe_creates_finishes_and_reads_a_session() {
    let root = unique_test_root();
    let session_id = SessionId::from_u128(0x0123_4567_89ab_cdef_0011_2233_4455_6677);
    let clock = ClockCalibration::new(10_000_000, 123_000, 1_800_000_000_000_000_000);
    let config = SessionConfig::new(
        "20260803-225742-probe",
        "minimal-probe",
        session_id,
        7,
        clock.origin_utc_unix_ns,
        clock,
    );
    let mut store = SessionStore::create(&root, config).expect("create probe session");
    let session_directory = store.directory().to_path_buf();

    let mut header = EventHeader::new(provider::PRODUCT, 1);
    header.sequence = 1;
    header.session_generation = 7;
    header.monotonic_ticks = 124_000;
    header.duration_ticks = 250;
    header.operation_id = 41;
    let event = EventRecord::new(header, b"minimal-probe-event".to_vec()).expect("probe event");
    assert_eq!(
        store
            .write_events(&[event], StoreWriteMode::Normal)
            .expect("write probe event"),
        StoreWriteOutcome::Written
    );
    store
        .write_dictionary(
            &DictionaryRecord::public_string(1, "minimal-probe-provider")
                .expect("probe dictionary"),
        )
        .expect("write probe dictionary");
    let finished_directory = store
        .finish(SessionFinalization {
            providers: Vec::new(),
            recorder: RecorderStatistics::default(),
        })
        .expect("finish probe session");
    assert_eq!(finished_directory, session_directory);

    let readback = read_session(&session_directory).expect("read probe session");
    assert!(readback.complete);
    assert!(!readback.event_files[0].truncated_tail);
    assert_eq!(readback.manifest.recorder, "yddr");
    assert_eq!(readback.manifest.component, "minimal-probe");
    assert_eq!(readback.manifest.session_id, session_id.to_string());
    assert_eq!(readback.event_files[0].events.len(), 1);
    assert_eq!(
        readback.event_files[0].events[0].payload,
        b"minimal-probe-event"
    );
    assert_eq!(readback.event_files[0].events[0].header.operation_id, 41);
    assert_eq!(readback.dictionary.records.len(), 1);
    assert!(readback.summary.is_some());

    fs::remove_dir_all(&root).expect("remove probe test directory");
}

fn unique_test_root() -> PathBuf {
    let sequence = NEXT_TEST_DIRECTORY.fetch_add(1, Ordering::Relaxed);
    let now = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .expect("test clock should be after epoch")
        .as_nanos();
    std::env::temp_dir().join(format!(
        "yddr-minimal-probe-{}-{now}-{sequence}",
        std::process::id()
    ))
}
