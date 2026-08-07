use std::panic::AssertUnwindSafe;
use std::time::Duration;
use std::time::Instant;

use crossbeam_channel::Receiver;
use crossbeam_channel::RecvTimeoutError;

use super::CaptureCounts;
use super::IncidentCloseReason;
use super::IncidentCoordinator;
use super::IncidentFinalization;
use super::SNAPSHOT_CALLBACK_BUDGET;
use super::SnapshotCapture;
use super::SnapshotPhase;
use super::SnapshotRequestContext;
use crate::DiagnosticContext;
use crate::EventPriority;
use crate::EventRecord;
use crate::IncidentSummaryEvent;
use crate::ProductSnapshot;
use crate::ProviderSession;
use crate::RecordOutcome;
use crate::SnapshotEntry;
use crate::SnapshotEvent;
use crate::runtime::identity::next_runtime_id;
use crate::runtime::metadata::current_monotonic_ticks;
use crate::schema::encode_incident_summary;
use crate::schema::encode_snapshot;
use crate::schema::incident_summary_flag;
use crate::schema::product_event_kind;
use crate::schema::provider;
use crate::schema::snapshot_flag;
use crate::schema::snapshot_kind;
use crate::schema::snapshot_source;

const EXPIRATION_POLL: Duration = Duration::from_millis(50);
const SNAPSHOT_RESULT_CODE_FIELD: u32 = u32::MAX;

pub(super) enum WorkerCommand {
    CaptureStart {
        generation: u64,
        incident_id: u64,
    },
    Finalize(IncidentFinalization),
    Stop {
        active: Option<IncidentFinalization>,
    },
}

#[derive(Debug)]
pub(super) enum WorkerExit {
    Stopped,
    Failed(String),
}

pub(super) fn run_worker(
    coordinator: IncidentCoordinator,
    session: ProviderSession,
    normal: Receiver<WorkerCommand>,
    final_command: Receiver<WorkerCommand>,
    ready: crossbeam_channel::Sender<()>,
) -> WorkerExit {
    if ready.send(()).is_err() {
        return WorkerExit::Failed("YDDR incident worker ready channel disconnected".to_string());
    }
    loop {
        if let Ok(command) = final_command.try_recv() {
            return process_final_command(&coordinator, &session, &normal, command);
        }
        match normal.recv_timeout(EXPIRATION_POLL) {
            Ok(command) => process_normal_command(&coordinator, &session, command),
            Err(RecvTimeoutError::Timeout) => {
                if let Some(finalization) = coordinator.take_expired(current_monotonic_ticks()) {
                    finalize_incident(&coordinator, &session, finalization, false);
                }
            }
            Err(RecvTimeoutError::Disconnected) => {
                return WorkerExit::Failed(
                    "YDDR incident worker command channel disconnected".to_string(),
                );
            }
        }
    }
}

fn process_normal_command(
    coordinator: &IncidentCoordinator,
    session: &ProviderSession,
    command: WorkerCommand,
) {
    match command {
        WorkerCommand::CaptureStart {
            generation,
            incident_id,
        } => {
            if generation == session.info().generation {
                let counts = capture_snapshots(
                    coordinator,
                    session,
                    SnapshotRequestContext {
                        generation,
                        incident_id,
                        phase: SnapshotPhase::IncidentStart,
                    },
                    false,
                );
                coordinator.observe_capture(incident_id, counts);
            }
        }
        WorkerCommand::Finalize(finalization) => {
            finalize_incident(coordinator, session, finalization, false);
        }
        WorkerCommand::Stop { .. } => {}
    }
}

fn process_final_command(
    coordinator: &IncidentCoordinator,
    session: &ProviderSession,
    normal: &Receiver<WorkerCommand>,
    command: WorkerCommand,
) -> WorkerExit {
    let WorkerCommand::Stop { active } = command else {
        return WorkerExit::Failed("invalid YDDR incident final command".to_string());
    };
    while let Ok(command) = normal.try_recv() {
        process_normal_command(coordinator, session, command);
    }
    if let Some(finalization) = active {
        finalize_incident(coordinator, session, finalization, false);
    }
    let counts = capture_snapshots(
        coordinator,
        session,
        SnapshotRequestContext {
            generation: session.info().generation,
            incident_id: 0,
            phase: SnapshotPhase::SessionFinal,
        },
        true,
    );
    coordinator.observe_capture(0, counts);
    WorkerExit::Stopped
}

fn finalize_incident(
    coordinator: &IncidentCoordinator,
    session: &ProviderSession,
    mut finalization: IncidentFinalization,
    final_reserve: bool,
) {
    let counts = capture_snapshots(
        coordinator,
        session,
        SnapshotRequestContext {
            generation: finalization.generation,
            incident_id: finalization.incident_id,
            phase: SnapshotPhase::IncidentFinal,
        },
        final_reserve,
    );
    coordinator.observe_capture(finalization.incident_id, counts);
    finalization.snapshot_requested = finalization
        .snapshot_requested
        .saturating_add(counts.requested);
    finalization.snapshot_captured = finalization
        .snapshot_captured
        .saturating_add(counts.captured);
    finalization.snapshot_unavailable = finalization
        .snapshot_unavailable
        .saturating_add(counts.unavailable);
    finalization.snapshot_failed = finalization.snapshot_failed.saturating_add(counts.failed);
    finalization.snapshot_dropped = finalization.snapshot_dropped.saturating_add(counts.dropped);
    let close_flag = match finalization.close_reason {
        IncidentCloseReason::WindowElapsed => incident_summary_flag::WINDOW_ELAPSED,
        IncidentCloseReason::Replaced => incident_summary_flag::REPLACED,
        IncidentCloseReason::SessionStopped => incident_summary_flag::SESSION_STOPPED,
    };
    let frequency = coordinator.clock_frequency();
    let event = IncidentSummaryEvent {
        flags: close_flag | finalization.trigger_flags,
        trigger_count: finalization.trigger_count,
        snapshot_requested: finalization.snapshot_requested,
        snapshot_captured: finalization.snapshot_captured,
        snapshot_unavailable: finalization.snapshot_unavailable,
        snapshot_failed: finalization.snapshot_failed,
        snapshot_dropped: finalization.snapshot_dropped,
        product_events: finalization.product_events,
        winapi_events: finalization.winapi_events,
        process_events: finalization.process_events,
        started_ticks: finalization.started_ticks,
        ended_ticks: finalization.ended_ticks,
        pre_window_ticks: frequency.saturating_mul(5),
        post_window_ticks: frequency.saturating_mul(5),
        incident_kind: finalization.kind,
        close_reason: finalization.close_reason as u32,
    };
    let mut header = DiagnosticContext::new()
        .with_incident_id(finalization.incident_id)
        .event_header(provider::PRODUCT, product_event_kind::INCIDENT_SUMMARY);
    header.session_generation = finalization.generation;
    header.monotonic_ticks = current_monotonic_ticks();
    header.result_code = i64::from(finalization.severity.raw());
    let record = EventRecord::new(header, encode_incident_summary(event))
        .expect("fixed incident summary must fit the event envelope");
    let outcome = record_event(session, final_reserve, record);
    coordinator.summary_written(outcome);
}

fn capture_snapshots(
    coordinator: &IncidentCoordinator,
    session: &ProviderSession,
    context: SnapshotRequestContext,
    final_reserve: bool,
) -> CaptureCounts {
    let mut counts = CaptureCounts::default();
    let status = coordinator.status();
    let snapshot = ProductSnapshot::new(
        snapshot_kind::INCIDENT_COORDINATOR,
        vec![
            SnapshotEntry::new(1, signed(status.active_incident_id)),
            SnapshotEntry::new(2, signed(status.active_until_ticks)),
            SnapshotEntry::new(3, i64::from(status.registered_snapshot_providers)),
            SnapshotEntry::new(4, signed(status.incidents_started)),
            SnapshotEntry::new(5, signed(status.incident_triggers_joined)),
            SnapshotEntry::new(6, signed(status.snapshots_requested)),
            SnapshotEntry::new(7, signed(status.snapshots_dropped)),
        ],
    )
    .expect("bounded incident coordinator snapshot")
    .with_source_id(snapshot_source::INCIDENT_COORDINATOR)
    .with_flags(phase_flag(context.phase));
    record_capture(
        session,
        context,
        final_reserve,
        SnapshotCapture::Captured(snapshot),
        snapshot_source::INCIDENT_COORDINATOR,
        snapshot_kind::INCIDENT_COORDINATOR,
        false,
        &mut counts,
    );

    for provider in coordinator.snapshot_providers() {
        let started = Instant::now();
        let capture = std::panic::catch_unwind(AssertUnwindSafe(|| (provider.callback)(context)))
            .unwrap_or(SnapshotCapture::Failed { code: 1 });
        let over_budget = started.elapsed() > SNAPSHOT_CALLBACK_BUDGET;
        record_capture(
            session,
            context,
            final_reserve,
            capture,
            provider.source_id,
            provider.snapshot_kind,
            over_budget,
            &mut counts,
        );
    }
    counts
}

#[allow(clippy::too_many_arguments)]
fn record_capture(
    session: &ProviderSession,
    context: SnapshotRequestContext,
    final_reserve: bool,
    capture: SnapshotCapture,
    source_id: u32,
    snapshot_kind: u32,
    over_budget: bool,
    counts: &mut CaptureCounts,
) {
    counts.requested = counts.requested.saturating_add(1);
    let budget_flag = if over_budget {
        snapshot_flag::BUDGET_EXCEEDED
    } else {
        0
    };
    let (snapshot, category) = match capture {
        SnapshotCapture::Captured(snapshot) => (
            {
                let flags = snapshot.flags();
                snapshot
                    .with_source_id(source_id)
                    .with_flags(flags | phase_flag(context.phase) | budget_flag)
            },
            CaptureCategory::Captured,
        ),
        SnapshotCapture::Unavailable { code } => (
            status_snapshot(
                snapshot_kind,
                source_id,
                phase_flag(context.phase) | snapshot_flag::UNAVAILABLE | budget_flag,
                code,
            ),
            CaptureCategory::Unavailable,
        ),
        SnapshotCapture::Failed { code } => (
            status_snapshot(
                snapshot_kind,
                source_id,
                phase_flag(context.phase) | snapshot_flag::FAILED | budget_flag,
                code,
            ),
            CaptureCategory::Failed,
        ),
    };
    let snapshot_id = next_runtime_id();
    let event = SnapshotEvent::new(snapshot_id, snapshot);
    let mut header = DiagnosticContext::new()
        .with_incident_id(context.incident_id)
        .with_snapshot_id(snapshot_id)
        .event_header(provider::PRODUCT, product_event_kind::SNAPSHOT);
    header.session_generation = context.generation;
    header.monotonic_ticks = current_monotonic_ticks();
    let record = EventRecord::new(header, encode_snapshot(&event))
        .expect("bounded product snapshot must fit the event envelope");
    if matches!(
        record_event(session, final_reserve, record),
        RecordOutcome::Queued { .. }
    ) {
        match category {
            CaptureCategory::Captured => counts.captured = counts.captured.saturating_add(1),
            CaptureCategory::Unavailable => {
                counts.unavailable = counts.unavailable.saturating_add(1)
            }
            CaptureCategory::Failed => counts.failed = counts.failed.saturating_add(1),
        }
    } else {
        counts.dropped = counts.dropped.saturating_add(1);
    }
}

fn status_snapshot(kind: u32, source_id: u32, flags: u32, code: i64) -> ProductSnapshot {
    ProductSnapshot::new(
        kind,
        vec![SnapshotEntry::new(SNAPSHOT_RESULT_CODE_FIELD, code)],
    )
    .expect("single-entry snapshot")
    .with_source_id(source_id)
    .with_flags(flags)
}

fn record_event(
    session: &ProviderSession,
    final_reserve: bool,
    event: EventRecord,
) -> RecordOutcome {
    if final_reserve {
        session.record_final_event(EventPriority::Critical, event)
    } else {
        session.record_event(EventPriority::Critical, event)
    }
}

fn phase_flag(phase: SnapshotPhase) -> u32 {
    match phase {
        SnapshotPhase::IncidentStart => snapshot_flag::INCIDENT_START,
        SnapshotPhase::IncidentFinal => snapshot_flag::INCIDENT_FINAL,
        SnapshotPhase::SessionFinal => snapshot_flag::SESSION_FINAL,
    }
}

fn signed(value: u64) -> i64 {
    i64::try_from(value).unwrap_or(i64::MAX)
}

#[derive(Clone, Copy)]
enum CaptureCategory {
    Captured,
    Unavailable,
    Failed,
}
