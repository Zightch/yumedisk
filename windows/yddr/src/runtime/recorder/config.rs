use std::time::Duration;

use crate::SessionStoreLimits;
use crate::schema::CHUNK_HEADER_BYTES;
use crate::schema::EVENT_FILE_HEADER_BYTES;
use crate::schema::EVENT_HEADER_BYTES;

const DEFAULT_NORMAL_CAPACITY: usize = 16_384;
const DEFAULT_CRITICAL_CAPACITY: usize = 2_048;
const DEFAULT_MAX_BATCH_EVENTS: usize = 256;
const DEFAULT_MAX_BATCH_BYTES: usize = 1024 * 1024;
const DEFAULT_FLUSH_INTERVAL: Duration = Duration::from_millis(250);
const MAX_QUEUE_CAPACITY: usize = 1_000_000;
const MAX_BATCH_EVENTS: usize = 65_536;
const MAX_BATCH_BYTES: usize = 8 * 1024 * 1024;
const MAX_FLUSH_INTERVAL: Duration = Duration::from_secs(60);
const CAPACITY_EVENT_PAYLOAD_BYTES: usize = b"event_capacity_reached".len();
const MINIMUM_FINAL_EVENT_RESERVE_BYTES: u64 = (EVENT_FILE_HEADER_BYTES
    + CHUNK_HEADER_BYTES
    + EVENT_HEADER_BYTES
    + CAPACITY_EVENT_PAYLOAD_BYTES) as u64;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct RecorderConfig {
    normal_capacity: usize,
    critical_capacity: usize,
    max_batch_events: usize,
    max_batch_bytes: usize,
    flush_interval: Duration,
    store_limits: SessionStoreLimits,
}

impl RecorderConfig {
    pub fn with_queue_capacities(mut self, normal: usize, critical: usize) -> Self {
        self.normal_capacity = normal;
        self.critical_capacity = critical;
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

    pub fn max_batch_events(&self) -> usize {
        self.max_batch_events
    }

    pub fn max_batch_bytes(&self) -> usize {
        self.max_batch_bytes
    }

    pub fn flush_interval(&self) -> Duration {
        self.flush_interval
    }

    pub fn store_limits(&self) -> SessionStoreLimits {
        self.store_limits
    }

    pub(crate) fn validate(&self) -> Result<(), String> {
        self.store_limits.validate()?;
        if self.normal_capacity == 0
            || self.critical_capacity == 0
            || self.normal_capacity > MAX_QUEUE_CAPACITY
            || self.critical_capacity > MAX_QUEUE_CAPACITY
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
        if self.store_limits.final_event_reserve_bytes < MINIMUM_FINAL_EVENT_RESERVE_BYTES {
            return Err(format!(
                "final event reserve must be at least {MINIMUM_FINAL_EVENT_RESERVE_BYTES} bytes"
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
            max_batch_events: DEFAULT_MAX_BATCH_EVENTS,
            max_batch_bytes: DEFAULT_MAX_BATCH_BYTES,
            flush_interval: DEFAULT_FLUSH_INTERVAL,
            store_limits: SessionStoreLimits::default(),
        }
    }
}
