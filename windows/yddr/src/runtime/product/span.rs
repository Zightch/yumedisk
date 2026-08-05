use super::DiagnosticContext;
use super::ProductRecorder;
use super::recorder::RecordMetadata;
use crate::EventPriority;
use crate::RecordOutcome;
use crate::RuntimePoint;
use crate::schema::SpanEvent;
use crate::schema::product_event_kind;
use crate::schema::span_flag;

#[derive(Debug)]
pub struct ProductSpan {
    recorder: Option<ProductRecorder>,
    priority: EventPriority,
    context: DiagnosticContext,
    point: RuntimePoint,
    parent_span_id: u64,
    started_ticks: u64,
    begin_outcome: RecordOutcome,
}

impl ProductSpan {
    pub(crate) fn start(
        recorder: ProductRecorder,
        priority: EventPriority,
        parent_context: DiagnosticContext,
        point: RuntimePoint,
    ) -> Self {
        let span_id = recorder.next_id();
        let parent_span_id = parent_context.span_id();
        let mut context = parent_context.with_span_id(span_id);
        let admission = recorder.record_span(
            priority,
            context,
            product_event_kind::SPAN_BEGIN,
            SpanEvent {
                point,
                span_id,
                parent_span_id,
                flags: 0,
            },
            RecordMetadata::default(),
        );
        let admitted = matches!(admission.outcome, RecordOutcome::Queued { .. });
        if admitted {
            context = context
                .with_diagnostic_generation(admission.generation)
                .with_incident_id(admission.incident_id);
        }
        Self {
            recorder: admitted.then_some(recorder),
            priority,
            context,
            point,
            parent_span_id,
            started_ticks: admission.monotonic_ticks,
            begin_outcome: admission.outcome,
        }
    }

    pub const fn span_id(&self) -> u64 {
        self.context.span_id()
    }

    pub const fn context(&self) -> DiagnosticContext {
        self.context
    }

    pub const fn begin_outcome(&self) -> RecordOutcome {
        self.begin_outcome
    }

    pub fn finish(mut self, result_code: i64) -> RecordOutcome {
        self.finish_inner(0, result_code)
    }

    fn finish_inner(&mut self, flags: u32, result_code: i64) -> RecordOutcome {
        let Some(recorder) = self.recorder.take() else {
            return RecordOutcome::Disabled;
        };
        recorder
            .record_span(
                self.priority,
                self.context,
                product_event_kind::SPAN_END,
                SpanEvent {
                    point: self.point,
                    span_id: self.context.span_id(),
                    parent_span_id: self.parent_span_id,
                    flags,
                },
                RecordMetadata::span_end(
                    self.started_ticks,
                    result_code,
                    flags & span_flag::ABANDONED != 0,
                ),
            )
            .outcome
    }
}

impl Drop for ProductSpan {
    fn drop(&mut self) {
        if self.recorder.is_some() {
            let _ = self.finish_inner(span_flag::ABANDONED, 0);
        }
    }
}
