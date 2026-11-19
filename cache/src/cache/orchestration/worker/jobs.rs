use std::sync::mpsc::SyncSender;
use std::sync::{Arc, Condvar};

use super::super::WorkerJob;
use crate::CacheError;
#[cfg(any(test, feature = "test-hooks"))]
use crate::cache::state::CacheRuntimeState;
use crate::cache::state::WorkerAction;
#[cfg(any(test, feature = "test-hooks"))]
use crate::test_support::TempConcurrencyRecorder;

impl<R> super::super::super::Cache<R> {
    pub(super) fn background_job_from_action(action: WorkerAction) -> WorkerJob {
        match action {
            WorkerAction::SnapshotTempWrite(queued) => WorkerJob::SnapshotTempWrite {
                queued,
                reply: None,
            },
            WorkerAction::FlushTemp {
                block_index,
                block_base,
            } => WorkerJob::FlushTempToRight {
                block_index,
                block_base,
            },
            WorkerAction::DeleteTemp { block_index } => WorkerJob::DeleteTemp { block_index },
            WorkerAction::DrainPreWrite(drain) => WorkerJob::DrainPreWriteToTemp {
                drain,
                allow_deferred_failure: true,
                reply: None,
            },
        }
    }

    pub(super) fn send_unit_reply(
        reply: Option<SyncSender<Result<(), CacheError>>>,
        result: Result<(), CacheError>,
    ) {
        if let Some(reply) = reply {
            let _ = reply.send(result);
        }
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub(super) fn record_temp_counts(
        temp_concurrency: &TempConcurrencyRecorder,
        state: &CacheRuntimeState,
    ) {
        temp_concurrency.record_in_flight(state.temp_in_flight_count());
        temp_concurrency.record_flush_in_flight(state.temp_flush_in_flight_count());
        temp_concurrency
            .record_snapshot_write_in_flight(state.temp_snapshot_write_in_flight_count());
        temp_concurrency.record_live(state.temp_live_count());
    }

    pub(super) fn notify_runtime_condvars(
        state_changed: &Arc<Condvar>,
        block_local_changed: &Arc<Condvar>,
        resident_admission_changed: &Arc<Condvar>,
    ) {
        state_changed.notify_all();
        block_local_changed.notify_all();
        resident_admission_changed.notify_all();
    }
}
