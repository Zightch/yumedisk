use std::sync::Arc;
use std::sync::LazyLock;

use super::DiagnosticContext;
use super::ProductSpan;
use super::stack::ProductStackRegistry;
use crate::CounterEvent;
use crate::DiagnosticHub;
use crate::EventPriority;
use crate::EventRecord;
use crate::IncidentEvent;
use crate::IncidentSeverity;
use crate::ProductSnapshot;
use crate::RecordOutcome;
use crate::RuntimePoint;
use crate::SnapshotEvent;
use crate::StateTransitionEvent;
use crate::runtime::IncidentTrigger;
use crate::runtime::identity::next_runtime_id;
use crate::runtime::metadata::current_monotonic_ticks;
use crate::runtime::process_hub_arc;
use crate::schema::SpanEvent;
use crate::schema::encode_counter;
use crate::schema::encode_incident;
use crate::schema::encode_instant;
use crate::schema::encode_snapshot;
use crate::schema::encode_span;
use crate::schema::encode_state_transition;
use crate::schema::incident_flag;
use crate::schema::incident_kind;
use crate::schema::product_event_kind;
use crate::schema::provider;

static PROCESS_PRODUCT_RECORDER: LazyLock<ProductRecorder> =
    LazyLock::new(|| ProductRecorder::new(process_hub_arc()));

#[derive(Clone)]
pub struct ProductRecorder {
    hub: Arc<DiagnosticHub>,
    stacks: Arc<ProductStackRegistry>,
}

impl ProductRecorder {
    pub(crate) fn new(hub: Arc<DiagnosticHub>) -> Self {
        Self {
            hub,
            stacks: Arc::new(ProductStackRegistry::default()),
        }
    }

    pub fn new_operation_context(&self) -> DiagnosticContext {
        let context = DiagnosticContext::new().with_operation_id(self.next_id());
        match self.hub.active_generation() {
            Some(generation) => context.with_diagnostic_generation(generation),
            None => context,
        }
    }

    pub fn instant(
        &self,
        priority: EventPriority,
        context: DiagnosticContext,
        point: RuntimePoint,
    ) -> RecordOutcome {
        self.instant_with_result(priority, context, point, 0)
    }

    pub fn instant_with_result(
        &self,
        priority: EventPriority,
        context: DiagnosticContext,
        point: RuntimePoint,
        result_code: i64,
    ) -> RecordOutcome {
        self.record(
            priority,
            context,
            product_event_kind::INSTANT,
            RecordMetadata::with_result(result_code),
            |_| encode_instant(point),
        )
        .outcome
    }

    pub fn instant_with_stack(
        &self,
        priority: EventPriority,
        context: DiagnosticContext,
        point: RuntimePoint,
        result_code: i64,
    ) -> RecordOutcome {
        self.record(
            priority,
            context,
            product_event_kind::INSTANT,
            RecordMetadata::with_stack(result_code),
            |_| encode_instant(point),
        )
        .outcome
    }

    pub fn start_span(
        &self,
        priority: EventPriority,
        context: DiagnosticContext,
        point: RuntimePoint,
    ) -> ProductSpan {
        ProductSpan::start(self.clone(), priority, context, point)
    }

    pub fn counter(
        &self,
        priority: EventPriority,
        context: DiagnosticContext,
        event: CounterEvent,
    ) -> RecordOutcome {
        self.record(
            priority,
            context,
            product_event_kind::COUNTER,
            RecordMetadata::default(),
            |_| encode_counter(event),
        )
        .outcome
    }

    pub fn state_transition(
        &self,
        priority: EventPriority,
        context: DiagnosticContext,
        event: StateTransitionEvent,
    ) -> RecordOutcome {
        self.record(
            priority,
            context,
            product_event_kind::STATE_TRANSITION,
            RecordMetadata::default(),
            |_| encode_state_transition(event),
        )
        .outcome
    }

    pub fn incident(
        &self,
        context: DiagnosticContext,
        event: IncidentEvent,
        result_code: i64,
    ) -> RecordedIncident {
        let context = context.with_snapshot_id(0);
        let source_flags = event.flags
            & (incident_flag::SOURCE_TRANSPORT
                | incident_flag::SOURCE_SESSION
                | incident_flag::SOURCE_CACHE
                | incident_flag::SOURCE_DROP);
        let trigger = IncidentTrigger {
            kind: event.incident_kind,
            severity: event.severity,
            code: event.trigger_code,
            source_flag: incident_flag::SOURCE_PRODUCT | source_flags,
        };
        let admission = self.record(
            EventPriority::Critical,
            context,
            product_event_kind::INCIDENT,
            RecordMetadata::with_incident(result_code, trigger),
            |boundary_flag| {
                encode_incident(IncidentEvent {
                    flags: event.flags | incident_flag::SOURCE_PRODUCT | boundary_flag,
                    ..event
                })
            },
        );
        let context = context.with_incident_id(admission.incident_id);
        let context = match admission.generation {
            0 => context,
            generation => context.with_diagnostic_generation(generation),
        };
        let outcome = admission.outcome;
        RecordedIncident { context, outcome }
    }

    pub fn snapshot(
        &self,
        context: DiagnosticContext,
        snapshot: ProductSnapshot,
    ) -> RecordedSnapshot {
        let context = context.with_snapshot_id(self.next_id());
        let event = SnapshotEvent::new(context.snapshot_id(), snapshot);
        let admission = self.record(
            EventPriority::Critical,
            context,
            product_event_kind::SNAPSHOT,
            RecordMetadata::default(),
            move |_| encode_snapshot(&event),
        );
        let context = context.with_incident_id(admission.incident_id);
        let context = match admission.generation {
            0 => context,
            generation => context.with_diagnostic_generation(generation),
        };
        let outcome = admission.outcome;
        RecordedSnapshot { context, outcome }
    }

    pub(crate) fn next_id(&self) -> u64 {
        next_runtime_id()
    }

    pub(super) fn record_span(
        &self,
        priority: EventPriority,
        context: DiagnosticContext,
        event_kind: u16,
        event: SpanEvent,
        metadata: RecordMetadata,
    ) -> RecordAdmission {
        self.record(priority, context, event_kind, metadata, |_| {
            encode_span(event)
        })
    }

    fn record<EncodePayload>(
        &self,
        priority: EventPriority,
        mut context: DiagnosticContext,
        event_kind: u16,
        metadata: RecordMetadata,
        encode_payload: EncodePayload,
    ) -> RecordAdmission
    where
        EncodePayload: FnOnce(u32) -> Vec<u8>,
    {
        let lease = match context.diagnostic_generation() {
            0 => self.hub.try_enter(),
            generation => self.hub.try_enter_generation(generation),
        };
        let Some(lease) = lease else {
            return RecordAdmission::disabled();
        };
        let generation = lease.generation();
        let monotonic_ticks = current_monotonic_ticks();
        let duration_ticks = match metadata.duration_start_ticks {
            0 => 0,
            started_ticks => monotonic_ticks.saturating_sub(started_ticks),
        };
        let trigger = metadata.trigger.or_else(|| {
            if metadata.result_code != 0 {
                Some(IncidentTrigger {
                    kind: incident_kind::SYSTEM_ERROR,
                    severity: IncidentSeverity::ERROR,
                    code: metadata.result_code.unsigned_abs(),
                    source_flag: incident_flag::SOURCE_PRODUCT,
                })
            } else if metadata.duration_start_ticks != 0
                && lease.info().clock.frequency_hz != 0
                && duration_ticks >= lease.info().clock.frequency_hz.saturating_mul(2)
            {
                Some(IncidentTrigger {
                    kind: incident_kind::SLOW_CALL,
                    severity: IncidentSeverity::WARNING,
                    code: duration_ticks,
                    source_flag: incident_flag::SOURCE_PRODUCT,
                })
            } else {
                None
            }
        });
        let activation = trigger
            .map(|trigger| {
                self.hub
                    .incident_coordinator()
                    .activate(generation, monotonic_ticks, trigger)
            })
            .unwrap_or_else(crate::runtime::IncidentActivation::disabled);
        if context.incident_id() == 0 {
            let incident_id = if activation.incident_id != 0 {
                activation.incident_id
            } else {
                self.hub
                    .incident_coordinator()
                    .active_incident_id(generation, monotonic_ticks)
            };
            context = context.with_incident_id(incident_id);
        }
        let mut header = context.event_header(provider::PRODUCT, event_kind);
        header.session_generation = generation;
        header.monotonic_ticks = monotonic_ticks;
        header.duration_ticks = duration_ticks;
        header.result_code = metadata.result_code;
        if metadata.should_capture_stack(header.duration_ticks, lease.info().clock.frequency_hz) {
            header.stack_id =
                self.stacks
                    .capture_and_record(&lease, priority, header.incident_id != 0);
        }
        let recorded_header = header.clone();
        let event = EventRecord::new(header, encode_payload(activation.boundary_flag))
            .expect("bounded YDDR product payload must fit the event envelope");
        let outcome = lease.record_event(priority, event);
        let incidents = self.hub.incident_coordinator();
        incidents.observe_recorded_event(&recorded_header, outcome);
        incidents.request_start_snapshot(activation);
        RecordAdmission {
            outcome,
            generation,
            monotonic_ticks,
            incident_id: context.incident_id(),
        }
    }
}

impl std::fmt::Debug for ProductRecorder {
    fn fmt(&self, formatter: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        formatter
            .debug_struct("ProductRecorder")
            .field("active_generation", &self.hub.active_generation())
            .finish_non_exhaustive()
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct RecordedIncident {
    context: DiagnosticContext,
    outcome: RecordOutcome,
}

impl RecordedIncident {
    pub const fn context(self) -> DiagnosticContext {
        self.context
    }

    pub const fn incident_id(self) -> u64 {
        self.context.incident_id()
    }

    pub const fn outcome(self) -> RecordOutcome {
        self.outcome
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct RecordedSnapshot {
    context: DiagnosticContext,
    outcome: RecordOutcome,
}

impl RecordedSnapshot {
    pub const fn context(self) -> DiagnosticContext {
        self.context
    }

    pub const fn snapshot_id(self) -> u64 {
        self.context.snapshot_id()
    }

    pub const fn outcome(self) -> RecordOutcome {
        self.outcome
    }
}

pub fn product_recorder() -> &'static ProductRecorder {
    &PROCESS_PRODUCT_RECORDER
}

#[derive(Debug, Clone, Copy, Default)]
pub(super) struct RecordMetadata {
    duration_start_ticks: u64,
    result_code: i64,
    capture_stack: bool,
    capture_stack_on_failure: bool,
    capture_stack_on_slow: bool,
    trigger: Option<IncidentTrigger>,
}

impl RecordMetadata {
    const fn with_result(result_code: i64) -> Self {
        Self {
            duration_start_ticks: 0,
            result_code,
            capture_stack: false,
            capture_stack_on_failure: true,
            capture_stack_on_slow: false,
            trigger: None,
        }
    }

    const fn with_stack(result_code: i64) -> Self {
        Self {
            duration_start_ticks: 0,
            result_code,
            capture_stack: true,
            capture_stack_on_failure: false,
            capture_stack_on_slow: false,
            trigger: None,
        }
    }

    const fn with_incident(result_code: i64, trigger: IncidentTrigger) -> Self {
        Self {
            duration_start_ticks: 0,
            result_code,
            capture_stack: true,
            capture_stack_on_failure: false,
            capture_stack_on_slow: false,
            trigger: Some(trigger),
        }
    }

    pub(super) const fn span_end(
        started_ticks: u64,
        result_code: i64,
        capture_stack: bool,
    ) -> Self {
        Self {
            duration_start_ticks: started_ticks,
            result_code,
            capture_stack,
            capture_stack_on_failure: true,
            capture_stack_on_slow: true,
            trigger: None,
        }
    }

    fn should_capture_stack(self, duration_ticks: u64, frequency_hz: u64) -> bool {
        const SLOW_STACK_MILLISECONDS: u64 = 250;
        self.capture_stack
            || (self.capture_stack_on_failure && self.result_code != 0)
            || (self.capture_stack_on_slow
                && frequency_hz != 0
                && duration_ticks >= frequency_hz.saturating_mul(SLOW_STACK_MILLISECONDS) / 1_000)
    }
}

#[derive(Debug, Clone, Copy)]
pub(super) struct RecordAdmission {
    pub(super) outcome: RecordOutcome,
    pub(super) generation: u64,
    pub(super) monotonic_ticks: u64,
    pub(super) incident_id: u64,
}

impl RecordAdmission {
    const fn disabled() -> Self {
        Self {
            outcome: RecordOutcome::Disabled,
            generation: 0,
            monotonic_ticks: 0,
            incident_id: 0,
        }
    }
}

#[cfg(test)]
mod tests {
    use super::RecordMetadata;

    #[test]
    fn stack_policy_covers_failures_explicit_points_and_slow_spans() {
        let frequency = 10_000_000;
        assert!(RecordMetadata::with_result(997).should_capture_stack(0, frequency));
        assert!(RecordMetadata::with_stack(0).should_capture_stack(0, frequency));
        let slow = RecordMetadata::span_end(1, 0, false);
        assert!(!slow.should_capture_stack(2_499_999, frequency));
        assert!(slow.should_capture_stack(2_500_000, frequency));
        assert!(RecordMetadata::span_end(1, 0, true).should_capture_stack(0, frequency));
    }
}
