use std::time::Duration;

use crate::SessionStoreLimits;
use crate::schema::CHUNK_HEADER_BYTES;
use crate::schema::EVENT_FILE_HEADER_BYTES;
use crate::schema::EVENT_HEADER_BYTES;

const DEFAULT_NORMAL_CAPACITY: usize = 16_384;
const DEFAULT_CRITICAL_CAPACITY: usize = 2_048;
const DEFAULT_INCIDENT_CAPACITY: usize = 4_096;
const DEFAULT_MAX_BATCH_EVENTS: usize = 256;
const DEFAULT_MAX_BATCH_BYTES: usize = 1024 * 1024;
const DEFAULT_FLUSH_INTERVAL: Duration = Duration::from_millis(250);
const DEFAULT_WINDOW_DURATION: Duration = Duration::from_secs(60);
const MAX_QUEUE_CAPACITY: usize = 1_000_000;
const MAX_BATCH_EVENTS: usize = 65_536;
const MAX_BATCH_BYTES: usize = 8 * 1024 * 1024;
const MAX_FLUSH_INTERVAL: Duration = Duration::from_secs(60);
const MIN_WINDOW_DURATION: Duration = Duration::from_secs(1);
const MAX_WINDOW_DURATION: Duration = Duration::from_secs(24 * 60 * 60);
const NORMAL_CAPACITY_EVENT_PAYLOAD_BYTES: usize = b"event_capacity_reached".len();
const INCIDENT_CAPACITY_EVENT_PAYLOAD_BYTES: usize = b"incident_capacity_reached".len();
const fn marker_reserve_bytes(payload_bytes: usize) -> u64 {
    (EVENT_FILE_HEADER_BYTES + CHUNK_HEADER_BYTES + EVENT_HEADER_BYTES + payload_bytes) as u64
}
pub(super) const NORMAL_CAPACITY_MARKER_RESERVE_BYTES: u64 =
    marker_reserve_bytes(NORMAL_CAPACITY_EVENT_PAYLOAD_BYTES);
pub(super) const INCIDENT_CAPACITY_MARKER_RESERVE_BYTES: u64 =
    marker_reserve_bytes(INCIDENT_CAPACITY_EVENT_PAYLOAD_BYTES);
pub(super) const CAPACITY_MARKERS_RESERVE_BYTES: u64 =
    NORMAL_CAPACITY_MARKER_RESERVE_BYTES + INCIDENT_CAPACITY_MARKER_RESERVE_BYTES;
const MINIMUM_INCIDENT_EVENT_RESERVE_BYTES: u64 =
    (EVENT_FILE_HEADER_BYTES + CHUNK_HEADER_BYTES + EVENT_HEADER_BYTES) as u64;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct RecorderConfig {
    normal_capacity: usize,
    critical_capacity: usize,
    incident_capacity: usize,
    max_batch_events: usize,
    max_batch_bytes: usize,
    flush_interval: Duration,
    window_duration: Duration,
    store_limits: SessionStoreLimits,
}

impl RecorderConfig {
    pub fn with_queue_capacities(
        mut self,
        normal: usize,
        critical: usize,
        incident: usize,
    ) -> Self {
        self.normal_capacity = normal;
        self.critical_capacity = critical;
        self.incident_capacity = incident;
        self
    }

    pub fn with_batch_limits(mut self, events: usize, bytes: usize) -> Self {
        self.max_batch_events = events;
        self.max_batch_bytes = bytes;
        self
    }

    pub fn with_flush_interval(mut self, interval: Duration) -> Self {
        self.flush_interval = interval;
        self
    }

    pub fn with_window_duration(mut self, duration: Duration) -> Self {
        self.window_duration = duration;
        self
    }

    pub fn with_store_limits(mut self, limits: SessionStoreLimits) -> Self {
        self.store_limits = limits;
        self
    }

    pub fn normal_capacity(&self) -> usize {
        self.normal_capacity
    }

    pub fn critical_capacity(&self) -> usize {
        self.critical_capacity
    }

    pub fn incident_capacity(&self) -> usize {
        self.incident_capacity
    }

    pub fn max_batch_events(&self) -> usize {
        self.max_batch_events
    }

    pub fn max_batch_bytes(&self) -> usize {
        self.max_batch_bytes
    }

    pub fn flush_interval(&self) -> Duration {
        self.flush_interval
    }

    pub fn window_duration(&self) -> Duration {
        self.window_duration
    }

    pub fn store_limits(&self) -> SessionStoreLimits {
        self.store_limits
    }

    pub(crate) fn validate(&self) -> Result<(), String> {
        self.store_limits.validate()?;
        if self.normal_capacity == 0
            || self.critical_capacity == 0
            || self.incident_capacity == 0
            || self.normal_capacity > MAX_QUEUE_CAPACITY
            || self.critical_capacity > MAX_QUEUE_CAPACITY
            || self.incident_capacity > MAX_QUEUE_CAPACITY
        {
            return Err(format!(
                "queue capacities must be within 1..={MAX_QUEUE_CAPACITY}"
            ));
        }
        if self.max_batch_events == 0 || self.max_batch_events > MAX_BATCH_EVENTS {
            return Err(format!(
                "batch event limit must be within 1..={MAX_BATCH_EVENTS}"
            ));
        }
        if self.max_batch_bytes == 0 || self.max_batch_bytes > MAX_BATCH_BYTES {
            return Err(format!(
                "batch byte limit must be within 1..={MAX_BATCH_BYTES}"
            ));
        }
        if self.flush_interval.is_zero() || self.flush_interval > MAX_FLUSH_INTERVAL {
            return Err(format!(
                "flush interval must be within 1ns..={}s",
                MAX_FLUSH_INTERVAL.as_secs()
            ));
        }
        if self.window_duration < MIN_WINDOW_DURATION || self.window_duration > MAX_WINDOW_DURATION
        {
            return Err(format!(
                "window duration must be within {}..={} seconds",
                MIN_WINDOW_DURATION.as_secs(),
                MAX_WINDOW_DURATION.as_secs()
            ));
        }
        if self.store_limits.incident_event_reserve_bytes < MINIMUM_INCIDENT_EVENT_RESERVE_BYTES {
            return Err(format!(
                "incident event reserve must be at least {MINIMUM_INCIDENT_EVENT_RESERVE_BYTES} bytes"
            ));
        }
        if self.store_limits.final_event_reserve_bytes < CAPACITY_MARKERS_RESERVE_BYTES {
            return Err(format!(
                "final event reserve must be at least {CAPACITY_MARKERS_RESERVE_BYTES} bytes"
            ));
        }
        Ok(())
    }
}

impl Default for RecorderConfig {
    fn default() -> Self {
        Self {
            normal_capacity: DEFAULT_NORMAL_CAPACITY,
            critical_capacity: DEFAULT_CRITICAL_CAPACITY,
            incident_capacity: DEFAULT_INCIDENT_CAPACITY,
            max_batch_events: DEFAULT_MAX_BATCH_EVENTS,
            max_batch_bytes: DEFAULT_MAX_BATCH_BYTES,
            flush_interval: DEFAULT_FLUSH_INTERVAL,
            window_duration: DEFAULT_WINDOW_DURATION,
            store_limits: SessionStoreLimits::default(),
        }
    }
}
