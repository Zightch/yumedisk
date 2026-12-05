use serde::Deserialize;
use serde::Serialize;

use crate::schema::EVENT_SCHEMA_MAJOR;
use crate::schema::EVENT_SCHEMA_MINOR;
use crate::schema::SessionId;
use std::collections::BTreeMap;

use super::SessionStoreLimits;

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
pub struct ClockCalibration {
    pub frequency_hz: u64,
    pub origin_monotonic_ticks: u64,
    pub origin_utc_unix_ns: i64,
}

impl ClockCalibration {
    pub const fn new(
        frequency_hz: u64,
        origin_monotonic_ticks: u64,
        origin_utc_unix_ns: i64,
    ) -> Self {
        Self {
            frequency_hz,
            origin_monotonic_ticks,
            origin_utc_unix_ns,
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct SessionManifest {
    pub recorder: String,
    pub recorder_version: String,
    pub event_schema_major: u16,
    pub event_schema_minor: u16,
    pub component: String,
    pub session_id: String,
    pub session_generation: u64,
    pub process_id: u32,
    pub started_utc_unix_ns: i64,
    pub clock: ClockCalibration,
    pub window_duration_millis: u64,
    pub state: ManifestSessionState,
    pub event_files: Vec<String>,
    pub dictionary_file: String,
    pub limits: SessionStoreLimits,
    pub providers: Vec<ManifestProviderStatus>,
    pub statistics: Option<SessionStatistics>,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub(crate) struct SnapshotManifest {
    pub recorder: String,
    pub source_session_id: String,
    pub source_session_generation: u64,
    pub incident_id: u64,
    pub phase: String,
    pub captured_monotonic_ticks: u64,
    pub coverage_start_ticks: u64,
    pub coverage_end_ticks: u64,
    pub retained_event_count: u64,
    pub retained_event_bytes: u64,
    pub event_rate_per_second: u64,
    pub byte_rate_per_second: u64,
    pub files: Vec<SnapshotFile>,
    pub dictionary_file: String,
    pub complete: bool,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub(crate) struct SnapshotFile {
    pub name: String,
    pub bytes: u64,
}

impl SessionManifest {
    pub(crate) fn new(
        component: String,
        session_id: SessionId,
        session_generation: u64,
        started_utc_unix_ns: i64,
        clock: ClockCalibration,
        window_duration_millis: u64,
        limits: SessionStoreLimits,
    ) -> Self {
        Self {
            recorder: "yddr".to_string(),
            recorder_version: env!("CARGO_PKG_VERSION").to_string(),
            event_schema_major: EVENT_SCHEMA_MAJOR,
            event_schema_minor: EVENT_SCHEMA_MINOR,
            component,
            session_id: session_id.to_string(),
            session_generation,
            process_id: std::process::id(),
            started_utc_unix_ns,
            clock,
            window_duration_millis,
            state: ManifestSessionState::Recording,
            event_files: vec!["events-0001.bin".to_string()],
            dictionary_file: "dictionary.bin".to_string(),
            limits,
            providers: Vec::new(),
            statistics: None,
        }
    }
}

#[derive(Debug, Clone, Copy, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum ManifestSessionState {
    #[default]
    Recording,
    Complete,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct ManifestProviderStatus {
    pub name: String,
    pub state: String,
    pub last_error: Option<String>,
}

#[derive(Debug, Clone, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct RecorderStatistics {
    pub normal_enqueued: u64,
    pub critical_enqueued: u64,
    pub incident_enqueued: u64,
    pub final_enqueued: u64,
    pub normal_dropped_full: u64,
    pub critical_dropped_full: u64,
    pub incident_dropped_full: u64,
    pub incident_dropped_capacity: u64,
    pub dropped_closed: u64,
    pub dropped_stale_generation: u64,
    pub dropped_capacity: u64,
    pub dropped_collector_failed: u64,
    pub dropped_invalid_schema: u64,
    pub dictionary_dropped_capacity: u64,
    pub normal_max_depth: u64,
    pub critical_max_depth: u64,
    pub incident_max_depth: u64,
    pub final_max_depth: u64,
}

#[derive(Debug, Clone, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct SessionStatistics {
    pub recorder: RecorderStatistics,
    pub events_written: u64,
    pub event_chunks_written: u64,
    pub event_bytes_written: u64,
    pub dictionary_records_written: u64,
    pub dictionary_bytes_written: u64,
    pub event_capacity_reached: bool,
    pub incident_capacity_reached: bool,
    pub dictionary_capacity_reached: bool,
    pub observed_events: u64,
    pub observed_event_bytes: u64,
    pub event_rate_per_second: u64,
    pub byte_rate_per_second: u64,
    pub retained_window_ticks: u64,
    #[serde(default)]
    pub snapshot_skipped: u64,
    #[serde(default)]
    pub snapshot_completed: u64,
    #[serde(default)]
    pub snapshot_failed: u64,
    pub provider_event_counts: BTreeMap<u16, u64>,
    pub provider_event_bytes: BTreeMap<u16, u64>,
}
