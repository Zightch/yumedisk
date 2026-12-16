use std::time::Duration;

use backend_rust::BackendDiagnosticHandle;
use yddr::BudgetProbeExpired;
use yddr::BudgetProbeRegistration;
use yddr::BudgetProbeState;
use yddr::DiagnosticContext;
use yddr::IncidentEvent;
use yddr::IncidentSeverity;
use yddr::incident_kind;
use yddr::product_recorder;
use yddr::register_budget_probe;

/// AppKernel invariant waits are expected to finish within the same 5 second
/// control budget used by the host. This is a diagnostic threshold, not a
/// cancellation point.
pub const APP_KERNEL_DISK_WAIT_BUDGET: Duration = Duration::from_secs(5);

/// Register the AppKernel disk-wait budget probe. YDDR samples it only while a
/// diagnostic session is active; when a wait exceeds the budget the probe opens
/// the normal incident window and lets the existing snapshot providers capture
/// the scene. The registration is process-global and intentionally lives for
/// the life of the host.
pub fn register_appkernel_budget_probe(
    handle: BackendDiagnosticHandle,
) -> BudgetProbeRegistration {
    register_budget_probe(
        "appkernel-disk-wait",
        APP_KERNEL_DISK_WAIT_BUDGET,
        move || match handle.try_worst_disk_wait_state() {
            Some(wait) if wait.stage != 0 => BudgetProbeState::waiting(
                wait.stage,
                Duration::from_millis(wait.elapsed_ms),
                [
                    u64::from(wait.device_id),
                    u64::from(wait.host_callbacks_active),
                    u64::from(wait.workers_remaining),
                    u64::from(wait.generation),
                ],
            ),
            _ => BudgetProbeState::idle(),
        },
        |expired| record_appkernel_budget_expired(expired),
    )
}

fn record_appkernel_budget_expired(expired: BudgetProbeExpired) {
    let event = IncidentEvent::new(
        incident_kind::BUDGET_EXCEEDED,
        IncidentSeverity::ERROR,
        u64::from(expired.stage),
    );
    let _ = product_recorder().incident(
        DiagnosticContext::new(),
        event,
        expired.elapsed.as_millis().min(i64::MAX as u128) as i64,
    );
}
