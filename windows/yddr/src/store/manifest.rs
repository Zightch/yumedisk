use serde::Deserialize;
use serde::Serialize;

use crate::schema::EVENT_SCHEMA_MAJOR;
use crate::schema::EVENT_SCHEMA_MINOR;
use crate::schema::SessionId;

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
    pub event_files: Vec<String>,
}

impl SessionManifest {
    pub(crate) fn new(
        component: String,
        session_id: SessionId,
        session_generation: u64,
        started_utc_unix_ns: i64,
        clock: ClockCalibration,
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
            event_files: vec!["events-0001.bin".to_string()],
        }
    }
}
