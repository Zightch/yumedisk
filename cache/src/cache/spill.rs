use super::Cache;
use super::state::{CacheState, SpilledDirty, TempLifecycle, TempOpKind, TempWriteReservation};
#[cfg(any(test, feature = "test-hooks"))]
use crate::test_support::HookPoint;
use crate::{AtIo, CacheError};

impl<R: AtIo + 'static> Cache<R> {
    pub(super) fn write_dirty_victim_snapshot(
        &self,
        reservation: &TempWriteReservation,
    ) -> Result<(), CacheError> {
        #[cfg(any(test, feature = "test-hooks"))]
        self.deps
            .hooks()
            .reach_gate(HookPoint::BeforeDirtyVictimSpillTempWrite);
        let result = self
            .deps
            .temp()
            .write_block(reservation.block_index, &reservation.data);
        #[cfg(any(test, feature = "test-hooks"))]
        self.deps
            .hooks()
            .reach_gate(HookPoint::AfterDirtyVictimSpillTempWrite);
        result
    }

    pub(super) fn finish_dirty_victim_snapshot(
        &self,
        state: &mut CacheState,
        reservation: &TempWriteReservation,
        write_succeeded: bool,
    ) -> Result<(), CacheError> {
        let removed = state.active_temp_ops.remove(&reservation.block_index);
        debug_assert_eq!(removed, Some(TempOpKind::SnapshotWrite));
        if !write_succeeded {
            #[cfg(any(test, feature = "test-hooks"))]
            {
                self.deps
                    .temp_concurrency()
                    .record_completion(TempOpKind::SnapshotWrite);
                self.deps
                    .temp_concurrency()
                    .record_in_flight(state.temp_in_flight_count());
                self.deps
                    .temp_concurrency()
                    .record_live(state.temp_live_count());
            }
            return Ok(());
        }

        let evicted = state.resident.evict_block(reservation.block_index)?.ok_or(
            CacheError::InvariantViolation("resident dirty victim missing during spill finalize"),
        )?;
        let _ = state.resident_temp.remove(&reservation.block_index);
        if !state.can_reuse_retired_spilled_dirty(reservation.block_index) {
            return Err(CacheError::InvariantViolation(
                "spilled dirty block already exists during spill finalize",
            ));
        }
        let replaced = state.spilled_dirty.insert(
            reservation.block_index,
            SpilledDirty {
                valid_len: evicted.entry.state.valid_len,
                lifecycle: TempLifecycle::Alive,
                reader_count: 0,
            },
        );
        if replaced.is_some_and(|previous| previous.lifecycle == TempLifecycle::Alive) {
            return Err(CacheError::InvariantViolation(
                "spilled dirty block already exists during spill finalize",
            ));
        }

        #[cfg(any(test, feature = "test-hooks"))]
        {
            self.deps
                .temp_concurrency()
                .record_completion(TempOpKind::SnapshotWrite);
            self.deps
                .temp_concurrency()
                .record_in_flight(state.temp_in_flight_count());
            self.deps
                .temp_concurrency()
                .record_live(state.temp_live_count());
        }

        Ok(())
    }
}
