use serde::Deserialize;
use serde::Serialize;

use crate::schema::CHUNK_HEADER_BYTES;
use crate::schema::DICTIONARY_FILE_HEADER_BYTES;
use crate::schema::EVENT_FILE_HEADER_BYTES;
use crate::schema::EVENT_HEADER_BYTES;

pub const DEFAULT_EVENT_FILE_MAX_BYTES: u64 = 64 * 1024 * 1024;
pub const DEFAULT_SESSION_EVENT_MAX_BYTES: u64 = 512 * 1024 * 1024;
pub const DEFAULT_INCIDENT_EVENT_RESERVE_BYTES: u64 = 16 * 1024 * 1024;
pub const DEFAULT_FINAL_EVENT_RESERVE_BYTES: u64 = 2 * 1024 * 1024;
pub const DEFAULT_DICTIONARY_MAX_BYTES: u64 = 64 * 1024 * 1024;
pub const DEFAULT_DICTIONARY_MAX_ENTRIES: u64 = 100_000;
pub const DEFAULT_SNAPSHOT_MAX_BYTES: u64 = 64 * 1024 * 1024;
pub const DEFAULT_SNAPSHOT_MAX_COUNT: u64 = 16;
pub const DEFAULT_SNAPSHOT_TOTAL_MAX_BYTES: u64 = 512 * 1024 * 1024;

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
pub struct SessionStoreLimits {
    pub event_file_max_bytes: u64,
    pub session_event_max_bytes: u64,
    pub incident_event_reserve_bytes: u64,
    pub final_event_reserve_bytes: u64,
    pub dictionary_max_bytes: u64,
    pub dictionary_max_entries: u64,
    #[serde(default = "default_snapshot_max_bytes")]
    pub snapshot_max_bytes: u64,
    #[serde(default = "default_snapshot_max_count")]
    pub snapshot_max_count: u64,
    #[serde(default = "default_snapshot_total_max_bytes")]
    pub snapshot_total_max_bytes: u64,
}

const fn default_snapshot_max_bytes() -> u64 {
    DEFAULT_SNAPSHOT_MAX_BYTES
}

const fn default_snapshot_max_count() -> u64 {
    DEFAULT_SNAPSHOT_MAX_COUNT
}

const fn default_snapshot_total_max_bytes() -> u64 {
    DEFAULT_SNAPSHOT_TOTAL_MAX_BYTES
}

impl SessionStoreLimits {
    pub const fn new(
        event_file_max_bytes: u64,
        session_event_max_bytes: u64,
        incident_event_reserve_bytes: u64,
        final_event_reserve_bytes: u64,
        dictionary_max_bytes: u64,
        dictionary_max_entries: u64,
    ) -> Self {
        Self {
            event_file_max_bytes,
            session_event_max_bytes,
            incident_event_reserve_bytes,
            final_event_reserve_bytes,
            dictionary_max_bytes,
            dictionary_max_entries,
            snapshot_max_bytes: DEFAULT_SNAPSHOT_MAX_BYTES,
            snapshot_max_count: DEFAULT_SNAPSHOT_MAX_COUNT,
            snapshot_total_max_bytes: DEFAULT_SNAPSHOT_TOTAL_MAX_BYTES,
        }
    }

    pub(crate) fn validate(self) -> Result<(), String> {
        let minimum_event_file =
            (EVENT_FILE_HEADER_BYTES + CHUNK_HEADER_BYTES + EVENT_HEADER_BYTES) as u64;
        if self.event_file_max_bytes < minimum_event_file {
            return Err(format!(
                "event_file_max_bytes must be at least {minimum_event_file}"
            ));
        }
        if self.session_event_max_bytes < minimum_event_file
            || self
                .incident_event_reserve_bytes
                .saturating_add(self.final_event_reserve_bytes)
                >= self.session_event_max_bytes
        {
            return Err(
                "session event limit must fit one event and exceed its incident and final reserves"
                    .to_string(),
            );
        }
        if self.dictionary_max_bytes < DICTIONARY_FILE_HEADER_BYTES as u64
            || self.dictionary_max_entries == 0
        {
            return Err("dictionary limits must fit its header and at least one entry".to_string());
        }
        if self.snapshot_max_bytes == 0 {
            return Err("snapshot_max_bytes must be non-zero".to_string());
        }
        if self.snapshot_max_count == 0 {
            return Err("snapshot_max_count must be non-zero".to_string());
        }
        if self.snapshot_total_max_bytes < self.snapshot_max_bytes {
            return Err("snapshot_total_max_bytes must be at least snapshot_max_bytes".to_string());
        }
        Ok(())
    }
}

impl Default for SessionStoreLimits {
    fn default() -> Self {
        Self {
            event_file_max_bytes: DEFAULT_EVENT_FILE_MAX_BYTES,
            session_event_max_bytes: DEFAULT_SESSION_EVENT_MAX_BYTES,
            incident_event_reserve_bytes: DEFAULT_INCIDENT_EVENT_RESERVE_BYTES,
            final_event_reserve_bytes: DEFAULT_FINAL_EVENT_RESERVE_BYTES,
            dictionary_max_bytes: DEFAULT_DICTIONARY_MAX_BYTES,
            dictionary_max_entries: DEFAULT_DICTIONARY_MAX_ENTRIES,
            snapshot_max_bytes: DEFAULT_SNAPSHOT_MAX_BYTES,
            snapshot_max_count: DEFAULT_SNAPSHOT_MAX_COUNT,
            snapshot_total_max_bytes: DEFAULT_SNAPSHOT_TOTAL_MAX_BYTES,
        }
    }
}
