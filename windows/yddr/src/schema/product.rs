use thiserror::Error;

use super::EventRecord;
use super::provider;

pub const PRODUCT_PAYLOAD_VERSION: u16 = 1;
pub const MAX_SNAPSHOT_ENTRIES: usize = 256;

const POINT_BYTES: usize = 56;
const SPAN_BYTES: usize = 72;
const COUNTER_BYTES: usize = 24;
const STATE_TRANSITION_BYTES: usize = 24;
const INCIDENT_BYTES: usize = 24;
const SNAPSHOT_HEADER_BYTES_V1: usize = 24;
const SNAPSHOT_HEADER_BYTES: usize = 32;
const SNAPSHOT_ENTRY_BYTES: usize = 16;
const INCIDENT_SUMMARY_BYTES: usize = 96;

pub mod product_event_kind {
    pub const INSTANT: u16 = 1;
    pub const SPAN_BEGIN: u16 = 2;
    pub const SPAN_END: u16 = 3;
    pub const COUNTER: u16 = 4;
    pub const STATE_TRANSITION: u16 = 5;
    pub const INCIDENT: u16 = 6;
    pub const SNAPSHOT: u16 = 7;
    pub const INCIDENT_SUMMARY: u16 = 8;
}

pub mod runtime_boundary {
    pub const APPLICATION_REQUEST: u16 = 1;
    pub const QUEUE: u16 = 2;
    pub const IO: u16 = 3;
    pub const ERROR_MAPPING: u16 = 4;
    pub const CONNECTION_LIFECYCLE: u16 = 5;
    pub const SESSION_LIFECYCLE: u16 = 6;
    pub const DROP_DECISION: u16 = 7;
}

pub mod span_flag {
    pub const ABANDONED: u32 = 1;
}

pub mod incident_kind {
    pub const SYSTEM_ERROR: u32 = 1;
    pub const SLOW_CALL: u32 = 2;
    pub const WINAPI_FAILURE: u32 = 3;
    pub const TRANSPORT_FAILURE: u32 = 4;
    pub const SESSION_UNAVAILABLE: u32 = 5;
    pub const DROP_DECISION: u32 = 6;
    pub const CACHE_FAILURE: u32 = 7;
    pub const BUDGET_EXCEEDED: u32 = 8;
}

pub mod incident_flag {
    pub const START: u32 = 1 << 0;
    pub const JOIN: u32 = 1 << 1;
    pub const SOURCE_PRODUCT: u32 = 1 << 8;
    pub const SOURCE_WINAPI: u32 = 1 << 9;
    pub const SOURCE_TRANSPORT: u32 = 1 << 10;
    pub const SOURCE_SESSION: u32 = 1 << 11;
    pub const SOURCE_CACHE: u32 = 1 << 12;
    pub const SOURCE_DROP: u32 = 1 << 13;
}

pub mod snapshot_flag {
    pub const INCIDENT_START: u32 = 1 << 0;
    pub const INCIDENT_FINAL: u32 = 1 << 1;
    pub const SESSION_FINAL: u32 = 1 << 2;
    pub const UNAVAILABLE: u32 = 1 << 3;
    pub const FAILED: u32 = 1 << 4;
    pub const BUDGET_EXCEEDED: u32 = 1 << 5;
}

pub mod snapshot_source {
    pub const INCIDENT_COORDINATOR: u32 = 1;
    pub const NETWORK_CORE: u32 = 2;
    pub const CACHE: u32 = 3;
    pub const BACKEND: u32 = 4;
    pub const NETWORK_MOUNTS: u32 = 5;
}

pub mod snapshot_kind {
    pub const INCIDENT_COORDINATOR: u32 = 1;
    pub const NETWORK_CONNECTION: u32 = 2;
    pub const NETWORK_TRANSPORT: u32 = 3;
    pub const NETWORK_DISK_SESSION: u32 = 4;
    pub const CACHE: u32 = 5;
    pub const BACKEND: u32 = 6;
    pub const NETWORK_MOUNTS: u32 = 7;
}

pub mod incident_summary_flag {
    pub const WINDOW_ELAPSED: u32 = 1 << 0;
    pub const REPLACED: u32 = 1 << 1;
    pub const SESSION_STOPPED: u32 = 1 << 2;
}

#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct RuntimePoint {
    pub boundary: u16,
    pub action: u16,
    pub operation_kind: u32,
    pub lane: u16,
    pub flags: u32,
    pub size_bytes: u64,
    pub offset: u64,
    pub length: u64,
    pub value: i64,
}

impl RuntimePoint {
    pub const fn new(boundary: u16, action: u16) -> Self {
        Self {
            boundary,
            action,
            operation_kind: 0,
            lane: 0,
            flags: 0,
            size_bytes: 0,
            offset: 0,
            length: 0,
            value: 0,
        }
    }

    pub const fn with_operation_kind(mut self, operation_kind: u32) -> Self {
        self.operation_kind = operation_kind;
        self
    }

    pub const fn with_lane(mut self, lane: u16) -> Self {
        self.lane = lane;
        self
    }

    pub const fn with_flags(mut self, flags: u32) -> Self {
        self.flags = flags;
        self
    }

    pub const fn with_size_bytes(mut self, size_bytes: u64) -> Self {
        self.size_bytes = size_bytes;
        self
    }

    pub const fn with_range(mut self, offset: u64, length: u64) -> Self {
        self.offset = offset;
        self.length = length;
        self
    }

    pub const fn with_value(mut self, value: i64) -> Self {
        self.value = value;
        self
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct SpanEvent {
    pub point: RuntimePoint,
    pub span_id: u64,
    pub parent_span_id: u64,
    pub flags: u32,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct CounterOperation(u16);

impl CounterOperation {
    pub const SET: Self = Self(1);
    pub const ADD: Self = Self(2);
    pub const OBSERVE: Self = Self(3);

    pub const fn from_raw(value: u16) -> Self {
        Self(value)
    }

    pub const fn raw(self) -> u16 {
        self.0
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct CounterEvent {
    pub counter_id: u32,
    pub operation: CounterOperation,
    pub flags: u32,
    pub value: i64,
}

impl CounterEvent {
    pub const fn new(counter_id: u32, operation: CounterOperation, value: i64) -> Self {
        Self {
            counter_id,
            operation,
            flags: 0,
            value,
        }
    }

    pub const fn with_flags(mut self, flags: u32) -> Self {
        self.flags = flags;
        self
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct StateTransitionEvent {
    pub state_machine_id: u32,
    pub previous_state: u32,
    pub current_state: u32,
    pub reason: u32,
    pub flags: u32,
}

impl StateTransitionEvent {
    pub const fn new(
        state_machine_id: u32,
        previous_state: u32,
        current_state: u32,
        reason: u32,
    ) -> Self {
        Self {
            state_machine_id,
            previous_state,
            current_state,
            reason,
            flags: 0,
        }
    }

    pub const fn with_flags(mut self, flags: u32) -> Self {
        self.flags = flags;
        self
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct IncidentSeverity(u16);

impl IncidentSeverity {
    pub const INFO: Self = Self(1);
    pub const WARNING: Self = Self(2);
    pub const ERROR: Self = Self(3);
    pub const FATAL: Self = Self(4);

    pub const fn from_raw(value: u16) -> Self {
        Self(value)
    }

    pub const fn raw(self) -> u16 {
        self.0
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct IncidentEvent {
    pub incident_kind: u32,
    pub severity: IncidentSeverity,
    pub flags: u32,
    pub trigger_code: u64,
}

impl IncidentEvent {
    pub const fn new(incident_kind: u32, severity: IncidentSeverity, trigger_code: u64) -> Self {
        Self {
            incident_kind,
            severity,
            flags: 0,
            trigger_code,
        }
    }

    pub const fn with_flags(mut self, flags: u32) -> Self {
        self.flags = flags;
        self
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct SnapshotEntry {
    pub field_id: u32,
    pub flags: u32,
    pub value: i64,
}

impl SnapshotEntry {
    pub const fn new(field_id: u32, value: i64) -> Self {
        Self {
            field_id,
            flags: 0,
            value,
        }
    }

    pub const fn with_flags(mut self, flags: u32) -> Self {
        self.flags = flags;
        self
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ProductSnapshot {
    snapshot_kind: u32,
    flags: u32,
    source_id: u32,
    entries: Vec<SnapshotEntry>,
}

impl ProductSnapshot {
    pub fn new(
        snapshot_kind: u32,
        entries: Vec<SnapshotEntry>,
    ) -> Result<Self, ProductEventCodecError> {
        if entries.len() > MAX_SNAPSHOT_ENTRIES {
            return Err(ProductEventCodecError::TooManySnapshotEntries {
                count: entries.len(),
                maximum: MAX_SNAPSHOT_ENTRIES,
            });
        }
        Ok(Self {
            snapshot_kind,
            flags: 0,
            source_id: 0,
            entries,
        })
    }

    pub fn with_flags(mut self, flags: u32) -> Self {
        self.flags = flags;
        self
    }

    pub fn with_source_id(mut self, source_id: u32) -> Self {
        self.source_id = source_id;
        self
    }

    pub const fn snapshot_kind(&self) -> u32 {
        self.snapshot_kind
    }

    pub const fn flags(&self) -> u32 {
        self.flags
    }

    pub const fn source_id(&self) -> u32 {
        self.source_id
    }

    pub fn entries(&self) -> &[SnapshotEntry] {
        &self.entries
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SnapshotEvent {
    snapshot_id: u64,
    snapshot: ProductSnapshot,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct IncidentSummaryEvent {
    pub flags: u32,
    pub trigger_count: u32,
    pub snapshot_requested: u32,
    pub snapshot_captured: u32,
    pub snapshot_unavailable: u32,
    pub snapshot_failed: u32,
    pub snapshot_dropped: u32,
    pub product_events: u64,
    pub winapi_events: u64,
    pub process_events: u64,
    pub started_ticks: u64,
    pub ended_ticks: u64,
    pub pre_window_ticks: u64,
    pub post_window_ticks: u64,
    pub incident_kind: u32,
    pub close_reason: u32,
}

impl SnapshotEvent {
    pub(crate) const fn new(snapshot_id: u64, snapshot: ProductSnapshot) -> Self {
        Self {
            snapshot_id,
            snapshot,
        }
    }

    pub const fn snapshot_id(&self) -> u64 {
        self.snapshot_id
    }

    pub const fn snapshot(&self) -> &ProductSnapshot {
        &self.snapshot
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum ProductEvent {
    Instant(RuntimePoint),
    SpanBegin(SpanEvent),
    SpanEnd(SpanEvent),
    Counter(CounterEvent),
    StateTransition(StateTransitionEvent),
    Incident(IncidentEvent),
    Snapshot(SnapshotEvent),
    IncidentSummary(IncidentSummaryEvent),
}

pub fn decode_product_event(
    event: &EventRecord,
) -> Result<Option<ProductEvent>, ProductEventCodecError> {
    if event.header.provider_id != provider::PRODUCT {
        return Ok(None);
    }
    let decoded = match event.header.event_kind {
        product_event_kind::INSTANT => ProductEvent::Instant(decode_point(&event.payload)?),
        product_event_kind::SPAN_BEGIN => ProductEvent::SpanBegin(decode_span(&event.payload)?),
        product_event_kind::SPAN_END => ProductEvent::SpanEnd(decode_span(&event.payload)?),
        product_event_kind::COUNTER => ProductEvent::Counter(decode_counter(&event.payload)?),
        product_event_kind::STATE_TRANSITION => {
            ProductEvent::StateTransition(decode_state_transition(&event.payload)?)
        }
        product_event_kind::INCIDENT => ProductEvent::Incident(decode_incident(&event.payload)?),
        product_event_kind::SNAPSHOT => ProductEvent::Snapshot(decode_snapshot(&event.payload)?),
        product_event_kind::INCIDENT_SUMMARY => {
            ProductEvent::IncidentSummary(decode_incident_summary(&event.payload)?)
        }
        _ => return Ok(None),
    };
    Ok(Some(decoded))
}

pub(crate) fn encode_instant(point: RuntimePoint) -> Vec<u8> {
    encode_point(point, POINT_BYTES)
}

pub(crate) fn encode_span(event: SpanEvent) -> Vec<u8> {
    let mut payload = encode_point(event.point, SPAN_BYTES);
    put_u64(&mut payload, 56, event.span_id);
    put_u64(&mut payload, 64, event.parent_span_id);
    put_u32(&mut payload, 20, event.flags);
    payload
}

pub(crate) fn encode_counter(event: CounterEvent) -> Vec<u8> {
    let mut payload = payload_with_prefix(COUNTER_BYTES);
    put_u32(&mut payload, 4, event.counter_id);
    put_u16(&mut payload, 8, event.operation.raw());
    put_u32(&mut payload, 12, event.flags);
    put_i64(&mut payload, 16, event.value);
    payload
}

pub(crate) fn encode_state_transition(event: StateTransitionEvent) -> Vec<u8> {
    let mut payload = payload_with_prefix(STATE_TRANSITION_BYTES);
    put_u32(&mut payload, 4, event.state_machine_id);
    put_u32(&mut payload, 8, event.previous_state);
    put_u32(&mut payload, 12, event.current_state);
    put_u32(&mut payload, 16, event.reason);
    put_u32(&mut payload, 20, event.flags);
    payload
}

pub(crate) fn encode_incident(event: IncidentEvent) -> Vec<u8> {
    let mut payload = payload_with_prefix(INCIDENT_BYTES);
    put_u32(&mut payload, 4, event.incident_kind);
    put_u16(&mut payload, 8, event.severity.raw());
    put_u32(&mut payload, 12, event.flags);
    put_u64(&mut payload, 16, event.trigger_code);
    payload
}

pub(crate) fn encode_snapshot(event: &SnapshotEvent) -> Vec<u8> {
    let total = SNAPSHOT_HEADER_BYTES + event.snapshot.entries.len() * SNAPSHOT_ENTRY_BYTES;
    let mut payload = vec![0; total];
    put_u16(&mut payload, 0, PRODUCT_PAYLOAD_VERSION);
    put_u16(&mut payload, 2, SNAPSHOT_HEADER_BYTES as u16);
    put_u32(&mut payload, 4, event.snapshot.snapshot_kind);
    put_u32(&mut payload, 8, event.snapshot.flags);
    put_u32(&mut payload, 12, event.snapshot.entries.len() as u32);
    put_u64(&mut payload, 16, event.snapshot_id);
    put_u32(&mut payload, 24, event.snapshot.source_id);
    for (index, entry) in event.snapshot.entries.iter().enumerate() {
        let offset = SNAPSHOT_HEADER_BYTES + index * SNAPSHOT_ENTRY_BYTES;
        put_u32(&mut payload, offset, entry.field_id);
        put_u32(&mut payload, offset + 4, entry.flags);
        put_i64(&mut payload, offset + 8, entry.value);
    }
    payload
}

pub(crate) fn encode_incident_summary(event: IncidentSummaryEvent) -> Vec<u8> {
    let mut payload = payload_with_prefix(INCIDENT_SUMMARY_BYTES);
    put_u32(&mut payload, 4, event.flags);
    put_u32(&mut payload, 8, event.trigger_count);
    put_u32(&mut payload, 12, event.snapshot_requested);
    put_u32(&mut payload, 16, event.snapshot_captured);
    put_u32(&mut payload, 20, event.snapshot_unavailable);
    put_u32(&mut payload, 24, event.snapshot_failed);
    put_u32(&mut payload, 28, event.snapshot_dropped);
    put_u64(&mut payload, 32, event.product_events);
    put_u64(&mut payload, 40, event.winapi_events);
    put_u64(&mut payload, 48, event.process_events);
    put_u64(&mut payload, 56, event.started_ticks);
    put_u64(&mut payload, 64, event.ended_ticks);
    put_u64(&mut payload, 72, event.pre_window_ticks);
    put_u64(&mut payload, 80, event.post_window_ticks);
    put_u32(&mut payload, 88, event.incident_kind);
    put_u32(&mut payload, 92, event.close_reason);
    payload
}

#[derive(Debug, Error, PartialEq, Eq)]
pub enum ProductEventCodecError {
    #[error("YDDR product payload is truncated: available={available}, required={required}")]
    Truncated { available: usize, required: usize },
    #[error("unsupported YDDR product payload version: {0}")]
    UnsupportedVersion(u16),
    #[error(
        "invalid YDDR product payload struct size: declared={declared}, minimum={minimum}, available={available}"
    )]
    InvalidStructSize {
        declared: usize,
        minimum: usize,
        available: usize,
    },
    #[error("too many YDDR snapshot entries: count={count}, maximum={maximum}")]
    TooManySnapshotEntries { count: usize, maximum: usize },
    #[error("YDDR snapshot entries are truncated: available={available}, required={required}")]
    TruncatedSnapshotEntries { available: usize, required: usize },
}

fn encode_point(point: RuntimePoint, struct_bytes: usize) -> Vec<u8> {
    let mut payload = payload_with_prefix(struct_bytes);
    put_u16(&mut payload, 4, point.boundary);
    put_u16(&mut payload, 6, point.action);
    put_u32(&mut payload, 8, point.operation_kind);
    put_u16(&mut payload, 12, point.lane);
    put_u32(&mut payload, 16, point.flags);
    put_u64(&mut payload, 24, point.size_bytes);
    put_u64(&mut payload, 32, point.offset);
    put_u64(&mut payload, 40, point.length);
    put_i64(&mut payload, 48, point.value);
    payload
}

fn payload_with_prefix(struct_bytes: usize) -> Vec<u8> {
    let mut payload = vec![0; struct_bytes];
    put_u16(&mut payload, 0, PRODUCT_PAYLOAD_VERSION);
    put_u16(&mut payload, 2, struct_bytes as u16);
    payload
}

fn decode_point(payload: &[u8]) -> Result<RuntimePoint, ProductEventCodecError> {
    validate_fixed_payload(payload, POINT_BYTES)?;
    Ok(decode_point_fields(payload))
}

fn decode_point_fields(payload: &[u8]) -> RuntimePoint {
    RuntimePoint {
        boundary: read_u16(payload, 4),
        action: read_u16(payload, 6),
        operation_kind: read_u32(payload, 8),
        lane: read_u16(payload, 12),
        flags: read_u32(payload, 16),
        size_bytes: read_u64(payload, 24),
        offset: read_u64(payload, 32),
        length: read_u64(payload, 40),
        value: read_i64(payload, 48),
    }
}

fn decode_span(payload: &[u8]) -> Result<SpanEvent, ProductEventCodecError> {
    validate_fixed_payload(payload, SPAN_BYTES)?;
    Ok(SpanEvent {
        point: decode_point_fields(payload),
        span_id: read_u64(payload, 56),
        parent_span_id: read_u64(payload, 64),
        flags: read_u32(payload, 20),
    })
}

fn decode_counter(payload: &[u8]) -> Result<CounterEvent, ProductEventCodecError> {
    validate_fixed_payload(payload, COUNTER_BYTES)?;
    Ok(CounterEvent {
        counter_id: read_u32(payload, 4),
        operation: CounterOperation::from_raw(read_u16(payload, 8)),
        flags: read_u32(payload, 12),
        value: read_i64(payload, 16),
    })
}

fn decode_state_transition(payload: &[u8]) -> Result<StateTransitionEvent, ProductEventCodecError> {
    validate_fixed_payload(payload, STATE_TRANSITION_BYTES)?;
    Ok(StateTransitionEvent {
        state_machine_id: read_u32(payload, 4),
        previous_state: read_u32(payload, 8),
        current_state: read_u32(payload, 12),
        reason: read_u32(payload, 16),
        flags: read_u32(payload, 20),
    })
}

fn decode_incident(payload: &[u8]) -> Result<IncidentEvent, ProductEventCodecError> {
    validate_fixed_payload(payload, INCIDENT_BYTES)?;
    Ok(IncidentEvent {
        incident_kind: read_u32(payload, 4),
        severity: IncidentSeverity::from_raw(read_u16(payload, 8)),
        flags: read_u32(payload, 12),
        trigger_code: read_u64(payload, 16),
    })
}

fn decode_snapshot(payload: &[u8]) -> Result<SnapshotEvent, ProductEventCodecError> {
    let header_bytes = validate_prefix(payload, SNAPSHOT_HEADER_BYTES_V1)?;
    let count = read_u32(payload, 12) as usize;
    if count > MAX_SNAPSHOT_ENTRIES {
        return Err(ProductEventCodecError::TooManySnapshotEntries {
            count,
            maximum: MAX_SNAPSHOT_ENTRIES,
        });
    }
    let entries_bytes = count.checked_mul(SNAPSHOT_ENTRY_BYTES).ok_or(
        ProductEventCodecError::TooManySnapshotEntries {
            count,
            maximum: MAX_SNAPSHOT_ENTRIES,
        },
    )?;
    let required = header_bytes.saturating_add(entries_bytes);
    if payload.len() < required {
        return Err(ProductEventCodecError::TruncatedSnapshotEntries {
            available: payload.len(),
            required,
        });
    }
    let mut entries = Vec::with_capacity(count);
    for index in 0..count {
        let offset = header_bytes + index * SNAPSHOT_ENTRY_BYTES;
        entries.push(SnapshotEntry {
            field_id: read_u32(payload, offset),
            flags: read_u32(payload, offset + 4),
            value: read_i64(payload, offset + 8),
        });
    }
    Ok(SnapshotEvent {
        snapshot_id: read_u64(payload, 16),
        snapshot: ProductSnapshot {
            snapshot_kind: read_u32(payload, 4),
            flags: read_u32(payload, 8),
            source_id: if header_bytes >= SNAPSHOT_HEADER_BYTES {
                read_u32(payload, 24)
            } else {
                0
            },
            entries,
        },
    })
}

fn decode_incident_summary(payload: &[u8]) -> Result<IncidentSummaryEvent, ProductEventCodecError> {
    validate_fixed_payload(payload, INCIDENT_SUMMARY_BYTES)?;
    Ok(IncidentSummaryEvent {
        flags: read_u32(payload, 4),
        trigger_count: read_u32(payload, 8),
        snapshot_requested: read_u32(payload, 12),
        snapshot_captured: read_u32(payload, 16),
        snapshot_unavailable: read_u32(payload, 20),
        snapshot_failed: read_u32(payload, 24),
        snapshot_dropped: read_u32(payload, 28),
        product_events: read_u64(payload, 32),
        winapi_events: read_u64(payload, 40),
        process_events: read_u64(payload, 48),
        started_ticks: read_u64(payload, 56),
        ended_ticks: read_u64(payload, 64),
        pre_window_ticks: read_u64(payload, 72),
        post_window_ticks: read_u64(payload, 80),
        incident_kind: read_u32(payload, 88),
        close_reason: read_u32(payload, 92),
    })
}

fn validate_fixed_payload(payload: &[u8], minimum: usize) -> Result<(), ProductEventCodecError> {
    validate_prefix(payload, minimum).map(|_| ())
}

fn validate_prefix(payload: &[u8], minimum: usize) -> Result<usize, ProductEventCodecError> {
    if payload.len() < 4 {
        return Err(ProductEventCodecError::Truncated {
            available: payload.len(),
            required: 4,
        });
    }
    let version = read_u16(payload, 0);
    if version != PRODUCT_PAYLOAD_VERSION {
        return Err(ProductEventCodecError::UnsupportedVersion(version));
    }
    let declared = read_u16(payload, 2) as usize;
    if declared < minimum || declared > payload.len() {
        return Err(ProductEventCodecError::InvalidStructSize {
            declared,
            minimum,
            available: payload.len(),
        });
    }
    Ok(declared)
}

fn put_u16(payload: &mut [u8], offset: usize, value: u16) {
    payload[offset..offset + 2].copy_from_slice(&value.to_le_bytes());
}

fn put_u32(payload: &mut [u8], offset: usize, value: u32) {
    payload[offset..offset + 4].copy_from_slice(&value.to_le_bytes());
}

fn put_u64(payload: &mut [u8], offset: usize, value: u64) {
    payload[offset..offset + 8].copy_from_slice(&value.to_le_bytes());
}

fn put_i64(payload: &mut [u8], offset: usize, value: i64) {
    payload[offset..offset + 8].copy_from_slice(&value.to_le_bytes());
}

fn read_u16(payload: &[u8], offset: usize) -> u16 {
    u16::from_le_bytes(payload[offset..offset + 2].try_into().expect("u16 field"))
}

fn read_u32(payload: &[u8], offset: usize) -> u32 {
    u32::from_le_bytes(payload[offset..offset + 4].try_into().expect("u32 field"))
}

fn read_u64(payload: &[u8], offset: usize) -> u64 {
    u64::from_le_bytes(payload[offset..offset + 8].try_into().expect("u64 field"))
}

fn read_i64(payload: &[u8], offset: usize) -> i64 {
    i64::from_le_bytes(payload[offset..offset + 8].try_into().expect("i64 field"))
}

#[cfg(test)]
mod tests {
    use super::CounterEvent;
    use super::CounterOperation;
    use super::IncidentEvent;
    use super::IncidentSeverity;
    use super::ProductEvent;
    use super::ProductSnapshot;
    use super::RuntimePoint;
    use super::SnapshotEntry;
    use super::SnapshotEvent;
    use super::SpanEvent;
    use super::StateTransitionEvent;
    use super::decode_product_event;
    use super::encode_counter;
    use super::encode_incident;
    use super::encode_instant;
    use super::encode_snapshot;
    use super::encode_span;
    use super::encode_state_transition;
    use super::product_event_kind;
    use crate::EventHeader;
    use crate::EventRecord;
    use crate::schema::provider;

    #[test]
    fn product_payloads_round_trip_all_runtime_primitives() {
        let point = RuntimePoint::new(2, 3)
            .with_operation_kind(0x10)
            .with_lane(4)
            .with_flags(5)
            .with_size_bytes(4096)
            .with_range(8192, 4096)
            .with_value(-7);
        assert_eq!(
            decode(product_event_kind::INSTANT, encode_instant(point)),
            ProductEvent::Instant(point)
        );

        let span = SpanEvent {
            point,
            span_id: 11,
            parent_span_id: 10,
            flags: 9,
        };
        assert_eq!(
            decode(product_event_kind::SPAN_BEGIN, encode_span(span)),
            ProductEvent::SpanBegin(span)
        );
        assert_eq!(
            decode(product_event_kind::SPAN_END, encode_span(span)),
            ProductEvent::SpanEnd(span)
        );

        let counter = CounterEvent::new(12, CounterOperation::ADD, -3).with_flags(2);
        assert_eq!(
            decode(product_event_kind::COUNTER, encode_counter(counter)),
            ProductEvent::Counter(counter)
        );
        let transition = StateTransitionEvent::new(13, 1, 2, 14).with_flags(3);
        assert_eq!(
            decode(
                product_event_kind::STATE_TRANSITION,
                encode_state_transition(transition)
            ),
            ProductEvent::StateTransition(transition)
        );
        let incident = IncidentEvent::new(15, IncidentSeverity::ERROR, 997).with_flags(4);
        assert_eq!(
            decode(product_event_kind::INCIDENT, encode_incident(incident)),
            ProductEvent::Incident(incident)
        );
        let snapshot = SnapshotEvent {
            snapshot_id: 16,
            snapshot: ProductSnapshot::new(17, vec![SnapshotEntry::new(18, 19).with_flags(5)])
                .expect("snapshot"),
        };
        assert_eq!(
            decode(product_event_kind::SNAPSHOT, encode_snapshot(&snapshot)),
            ProductEvent::Snapshot(snapshot)
        );
    }

    #[test]
    fn unknown_product_event_kind_remains_skippable() {
        let event = EventRecord::new(EventHeader::new(provider::PRODUCT, u16::MAX), vec![1, 2, 3])
            .expect("unknown product event");
        assert_eq!(decode_product_event(&event).expect("skip unknown"), None);
    }

    fn decode(event_kind: u16, payload: Vec<u8>) -> ProductEvent {
        let event = EventRecord::new(EventHeader::new(provider::PRODUCT, event_kind), payload)
            .expect("product event");
        decode_product_event(&event)
            .expect("decode product event")
            .expect("known product event")
    }
}
