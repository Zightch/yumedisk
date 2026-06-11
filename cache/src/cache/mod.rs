mod right_io;
mod state;
#[cfg(test)]
mod tests;
mod worker;

pub(crate) use self::state::TempOpKind;

use std::collections::HashMap;
use std::sync::{Arc, Condvar, Mutex, MutexGuard};
use std::thread::JoinHandle;
use std::time::{Duration, Instant};

use self::state::{
    CacheState, PrepareInsertResult, ReadBlockAction, ResidentTemp, SpilledDirty,
    TempWriteReservation, WaitReason, WriteBlockAction,
};
use crate::block::{BlockLayout, TouchedBlock};
use crate::deps::CacheDeps;
use crate::resident::{LoadState, QueueRef, TwoQueueResident};
#[cfg(test)]
use crate::temp::TempStore;
#[cfg(any(test, feature = "test-hooks"))]
use crate::test_support::{
    CacheSnapshot, HookPoint, SpilledDirtySnapshot, TempConcurrencySnapshot,
    TempFailureController, TempIoLogEntry, TempIoStats, TestHooks, WaitKind, WaitStatsSnapshot,
};
use crate::{AtIo, CacheConfig, CacheError};

#[derive(Debug)]
pub struct Cache<R> {
    config: CacheConfig,
    layout: BlockLayout,
    state: Arc<Mutex<CacheState>>,
    state_changed: Arc<Condvar>,
    deps: CacheDeps,
    right: Arc<R>,
    workers: Mutex<Vec<JoinHandle<()>>>,
}

impl<R: AtIo + 'static> Cache<R> {
    pub fn new(config: CacheConfig, right: R) -> Result<Self, CacheError> {
        let deps = CacheDeps::new(&config);
        Self::build(config, right, deps)
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub fn new_for_test(
        config: CacheConfig,
        right: R,
        hooks: TestHooks,
    ) -> Result<Self, CacheError> {
        let deps = CacheDeps::new(&config).with_test_hooks(hooks);
        Self::build(config, right, deps)
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub fn new_for_test_with_temp_failures(
        config: CacheConfig,
        right: R,
        hooks: TestHooks,
        temp_failures: TempFailureController,
    ) -> Result<Self, CacheError> {
        let deps = CacheDeps::new(&config)
            .with_test_hooks(hooks)
            .with_temp_failures(temp_failures);
        Self::build(config, right, deps)
    }

    fn build(config: CacheConfig, right: R, deps: CacheDeps) -> Result<Self, CacheError> {
        if config.temp_slots == 0 {
            return Err(CacheError::InvalidConfig(
                "temp_slots must be greater than 0",
            ));
        }

        let layout = BlockLayout::new(config.block_size_bytes)?;
        let state = Arc::new(Mutex::new(CacheState {
            resident: TwoQueueResident::new(
                config.fifo_capacity_blocks,
                config.lru_capacity_blocks,
                layout.block_size_usize()?,
            )?,
            spilled_dirty: HashMap::new(),
            resident_temp: HashMap::new(),
            active_temp_ops: HashMap::new(),
            foreground_dirty_eviction_waiters: 0,
            force_flush_requested: false,
            stop_requested: false,
        }));
        let state_changed = Arc::new(Condvar::new());
        let right = Arc::new(right);
        let workers = Self::spawn_flush_workers(
            config.clone(),
            layout.clone(),
            Arc::clone(&state),
            Arc::clone(&state_changed),
            deps.temp_clone(),
            Arc::clone(&right),
            #[cfg(any(test, feature = "test-hooks"))]
            deps.hooks().clone(),
            #[cfg(any(test, feature = "test-hooks"))]
            deps.temp_concurrency().clone(),
        );
        Ok(Self {
            deps,
            config,
            layout,
            state,
            state_changed,
            right,
            workers: Mutex::new(workers),
        })
    }

    pub fn config(&self) -> &CacheConfig {
        &self.config
    }

    pub fn right(&self) -> &R {
        self.right.as_ref()
    }

    pub fn wait_for_quiesce(&self, timeout: Duration) -> Result<(), CacheError> {
        let deadline = Instant::now()
            .checked_add(timeout)
            .ok_or(CacheError::TimedOut {
                operation: "cache quiesce",
                timeout,
            })?;
        let mut state = self.state.lock().unwrap();
        loop {
            if state.is_quiescent() {
                return Ok(());
            }

            let now = Instant::now();
            if now >= deadline {
                return Err(CacheError::TimedOut {
                    operation: "cache quiesce",
                    timeout,
                });
            }

            let remaining = deadline.saturating_duration_since(now);
            let wait_result = self.state_changed.wait_timeout(state, remaining).unwrap();
            state = wait_result.0;
            if wait_result.1.timed_out() && !state.is_quiescent() {
                return Err(CacheError::TimedOut {
                    operation: "cache quiesce",
                    timeout,
                });
            }
        }
    }

    pub fn flush_and_wait(&self, timeout: Duration) -> Result<(), CacheError> {
        let deadline = Instant::now()
            .checked_add(timeout)
            .ok_or(CacheError::TimedOut {
                operation: "cache flush",
                timeout,
            })?;
        let mut state = self.state.lock().unwrap();
        loop {
            if state.is_quiescent() {
                return Ok(());
            }
            if state.stop_requested {
                return Err(CacheError::Stopped);
            }

            state.force_flush_requested = true;
            self.state_changed.notify_all();

            let now = Instant::now();
            if now >= deadline {
                return Err(CacheError::TimedOut {
                    operation: "cache flush",
                    timeout,
                });
            }

            let remaining = deadline.saturating_duration_since(now);
            let wait_result = self.state_changed.wait_timeout(state, remaining).unwrap();
            state = wait_result.0;
            if wait_result.1.timed_out() && !state.is_quiescent() {
                return Err(CacheError::TimedOut {
                    operation: "cache flush",
                    timeout,
                });
            }
        }
    }

    pub fn read_locked(&self, offset: u64, buffer: &mut [u8]) -> Result<(), CacheError> {
        let touched_blocks = self.layout.touched_blocks(offset, buffer.len())?;
        let block_size = self.layout.block_size_usize()?;

        for touched in touched_blocks {
            self.read_touched_block(&touched, buffer, block_size)?;
        }

        Ok(())
    }

    pub fn write_locked(&self, offset: u64, data: &[u8]) -> Result<(), CacheError> {
        let touched_blocks = self.layout.touched_blocks(offset, data.len())?;
        let block_size = self.layout.block_size_usize()?;

        for touched in touched_blocks {
            self.write_touched_block(&touched, data, block_size)?;
        }

        Ok(())
    }

    #[allow(dead_code)]
    pub(crate) fn layout(&self) -> &BlockLayout {
        &self.layout
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub fn debug_snapshot(&self) -> CacheSnapshot {
        let snapshot = {
            let state = self.state.lock().unwrap();
            let mut resident = state.resident.debug_snapshot();
            for block in &mut resident.blocks {
                block.has_resident_temp = state.has_resident_temp(block.block_index);
            }
            let mut spilled_dirty = state
                .spilled_dirty
                .iter()
                .map(|(&block_index, spilled)| SpilledDirtySnapshot {
                    block_index,
                    valid_len: spilled.valid_len,
                })
                .collect::<Vec<_>>();
            spilled_dirty.sort_by_key(|block| block.block_index);

            let mut active_temp_blocks =
                state.active_temp_ops.keys().copied().collect::<Vec<_>>();
            active_temp_blocks.sort_unstable();

            CacheSnapshot {
                resident,
                spilled_dirty,
                active_temp_blocks,
                foreground_dirty_eviction_waiters: state.foreground_dirty_eviction_waiters,
                stop_requested: state.stop_requested,
            }
        };
        self.deps
            .hooks()
            .observe_state(HookPoint::DebugSnapshot, &snapshot);
        snapshot
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub fn take_temp_io_log(&self) -> Vec<TempIoLogEntry> {
        self.deps.temp().take_io_log()
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub fn temp_io_stats_snapshot(&self) -> TempIoStats {
        self.deps.temp().io_stats_snapshot()
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub fn wait_stats_snapshot(&self) -> WaitStatsSnapshot {
        self.deps.waits().snapshot()
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub fn temp_concurrency_snapshot(&self) -> TempConcurrencySnapshot {
        self.deps.temp_concurrency().snapshot()
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub fn reset_temp_concurrency(&self) {
        self.deps.temp_concurrency().reset();
    }

    #[cfg(test)]
    fn temp_store(&self) -> &TempStore {
        self.deps.temp()
    }

    #[cfg(test)]
    pub(crate) fn release_spilled_temp_for_test(&self, block_index: u64) -> Result<(), CacheError> {
        {
            let mut state = self.state.lock().unwrap();
            let removed = state.spilled_dirty.remove(&block_index);
            if removed.is_none() {
                return Err(CacheError::InvariantViolation(
                    "spilled dirty block missing during test temp release",
                ));
            }
        }
        self.deps.temp().remove_block(block_index)?;
        self.state_changed.notify_all();
        Ok(())
    }

    fn read_touched_block(
        &self,
        touched: &TouchedBlock,
        buffer: &mut [u8],
        valid_len: usize,
    ) -> Result<(), CacheError> {
        let mut waiting_for_temp_slot = false;
        loop {
            let mut state = self.state.lock().unwrap();
            if state.stop_requested {
                Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                return Err(CacheError::Stopped);
            }
            let action = match self.plan_read_touched_block(&mut state, touched, buffer, valid_len)
            {
                Ok(action) => action,
                Err(error) => {
                    Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                    return Err(error);
                }
            };

            match action {
                ReadBlockAction::Copied => {
                    Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                    return Ok(());
                }
                ReadBlockAction::WriteDirtyVictimSnapshot(reservation) => {
                    Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                    drop(state);
                    let write_result = self.write_dirty_victim_snapshot(&reservation);

                    let mut state = self.state.lock().unwrap();
                    self.finish_dirty_victim_snapshot(&mut state, &reservation, write_result.is_ok())?;
                    let result = write_result;
                    drop(state);
                    self.state_changed.notify_all();
                    result?;
                }
                ReadBlockAction::Wait(reason) => {
                    self.wait_for_state_change(state, &mut waiting_for_temp_slot, reason)?;
                }
                ReadBlockAction::LoadRemote {
                    block_index,
                    block_base,
                } => {
                    Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                    drop(state);
                    let mut loaded_block = vec![0u8; valid_len];
                    let read_result = self.read_right_block(block_base, &mut loaded_block);

                    let mut state = self.state.lock().unwrap();
                    match read_result {
                        Ok(()) => {
                            state
                                .resident
                                .finish_remote_load(block_index, loaded_block)?;
                            self.copy_ready_block(&state, touched, buffer)?;
                            drop(state);
                            self.state_changed.notify_all();
                            return Ok(());
                        }
                        Err(read_error) => match state.resident.abort_remote_load(block_index) {
                            Ok(()) => {
                                drop(state);
                                self.state_changed.notify_all();
                                return Err(read_error);
                            }
                            Err(rollback_error) => {
                                drop(state);
                                self.state_changed.notify_all();
                                return Err(rollback_error);
                            }
                        },
                    }
                }
            }
        }
    }

    fn write_touched_block(
        &self,
        touched: &TouchedBlock,
        data: &[u8],
        valid_len: usize,
    ) -> Result<(), CacheError> {
        let mut waiting_for_temp_slot = false;
        loop {
            let mut state = self.state.lock().unwrap();
            if state.stop_requested {
                Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                return Err(CacheError::Stopped);
            }
            let action = match self.plan_write_touched_block(&mut state, touched, data, valid_len) {
                Ok(action) => action,
                Err(error) => {
                    Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                    return Err(error);
                }
            };

            match action {
                WriteBlockAction::Patched => {
                    Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                    return Ok(());
                }
                WriteBlockAction::WriteDirtyVictimSnapshot(reservation) => {
                    Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                    drop(state);
                    let write_result = self.write_dirty_victim_snapshot(&reservation);

                    let mut state = self.state.lock().unwrap();
                    self.finish_dirty_victim_snapshot(&mut state, &reservation, write_result.is_ok())?;
                    let result = write_result;
                    drop(state);
                    self.state_changed.notify_all();
                    result?;
                }
                WriteBlockAction::Wait(reason) => {
                    self.wait_for_state_change(state, &mut waiting_for_temp_slot, reason)?;
                }
                WriteBlockAction::LoadRemote {
                    block_index,
                    block_base,
                } => {
                    Self::release_foreground_dirty_waiter(&mut state, &mut waiting_for_temp_slot)?;
                    drop(state);
                    let mut loaded_block = vec![0u8; valid_len];
                    let read_result = self.read_right_block(block_base, &mut loaded_block);

                    let mut state = self.state.lock().unwrap();
                    match read_result {
                        Ok(()) => {
                            state
                                .resident
                                .finish_remote_load(block_index, loaded_block)?;
                            drop(state);
                            self.state_changed.notify_all();
                            return Ok(());
                        }
                        Err(read_error) => match state.resident.abort_remote_load(block_index) {
                            Ok(()) => {
                                drop(state);
                                self.state_changed.notify_all();
                                return Err(read_error);
                            }
                            Err(rollback_error) => {
                                drop(state);
                                self.state_changed.notify_all();
                                return Err(rollback_error);
                            }
                        },
                    }
                }
            }
        }
    }

    fn wait_for_state_change(
        &self,
        mut state: MutexGuard<'_, CacheState>,
        waiting_for_temp_slot: &mut bool,
        reason: WaitReason,
    ) -> Result<(), CacheError> {
        match reason {
            WaitReason::Generic => {
                Self::release_foreground_dirty_waiter(&mut state, waiting_for_temp_slot)?;
            }
            WaitReason::DirtyEvictionTempSlot => {
                if !*waiting_for_temp_slot {
                    state.foreground_dirty_eviction_waiters += 1;
                    *waiting_for_temp_slot = true;
                }
            }
            WaitReason::SpilledDirtyFlush => {
                Self::release_foreground_dirty_waiter(&mut state, waiting_for_temp_slot)?;
                state.force_flush_requested = true;
                self.state_changed.notify_all();
            }
        }

        #[cfg(any(test, feature = "test-hooks"))]
        let wait_started_at = Instant::now();
        state = self.state_changed.wait(state).unwrap();
        #[cfg(any(test, feature = "test-hooks"))]
        self.deps.waits().record(
            match reason {
                WaitReason::Generic => WaitKind::Generic,
                WaitReason::DirtyEvictionTempSlot => WaitKind::TempSlot,
                WaitReason::SpilledDirtyFlush => WaitKind::SpilledDirtyFlush,
            },
            wait_started_at.elapsed(),
        );
        if state.stop_requested {
            Self::release_foreground_dirty_waiter(&mut state, waiting_for_temp_slot)?;
            return Err(CacheError::Stopped);
        }

        Ok(())
    }

    fn release_foreground_dirty_waiter(
        state: &mut CacheState,
        waiting_for_temp_slot: &mut bool,
    ) -> Result<(), CacheError> {
        if !*waiting_for_temp_slot {
            return Ok(());
        }
        if state.foreground_dirty_eviction_waiters == 0 {
            return Err(CacheError::InvariantViolation(
                "foreground dirty eviction waiter count underflow",
            ));
        }

        state.foreground_dirty_eviction_waiters -= 1;
        *waiting_for_temp_slot = false;
        Ok(())
    }

    fn plan_read_touched_block(
        &self,
        state: &mut CacheState,
        touched: &TouchedBlock,
        buffer: &mut [u8],
        valid_len: usize,
    ) -> Result<ReadBlockAction, CacheError> {
        if self.should_wait_for_resident_temp_op(state, touched.block_index) {
            return Ok(ReadBlockAction::Wait(WaitReason::Generic));
        }
        match state
            .resident
            .get(touched.block_index)
            .map(|entry| entry.state.load_state)
        {
            Some(LoadState::Ready) => {
                self.copy_ready_block(state, touched, buffer)?;
                self.record_resident_hit(state, touched.block_index)?;
                Ok(ReadBlockAction::Copied)
            }
            Some(LoadState::LoadingRemote) => Ok(ReadBlockAction::Wait(WaitReason::Generic)),
            None => {
                self.prepare_read_miss(state, touched.block_index, touched.block_base, valid_len)
            }
        }
    }

    fn plan_write_touched_block(
        &self,
        state: &mut CacheState,
        touched: &TouchedBlock,
        data: &[u8],
        valid_len: usize,
    ) -> Result<WriteBlockAction, CacheError> {
        if self.should_wait_for_resident_temp_op(state, touched.block_index) {
            return Ok(WriteBlockAction::Wait(WaitReason::Generic));
        }
        let patch_slice = self.patch_slice(touched, data)?;
        match state
            .resident
            .get(touched.block_index)
            .map(|entry| entry.state.load_state)
        {
            Some(LoadState::Ready) => {
                state.resident.patch_ready_block(
                    touched.block_index,
                    touched.block_range(),
                    patch_slice,
                )?;
                self.record_resident_hit(state, touched.block_index)?;
                Ok(WriteBlockAction::Patched)
            }
            Some(LoadState::LoadingRemote) => Ok(WriteBlockAction::Wait(WaitReason::Generic)),
            None => self.prepare_write_miss(
                state,
                touched.block_index,
                touched.block_base,
                touched.block_range(),
                patch_slice,
                valid_len,
            ),
        }
    }

    fn prepare_read_miss(
        &self,
        state: &mut CacheState,
        block_index: u64,
        block_base: u64,
        valid_len: usize,
    ) -> Result<ReadBlockAction, CacheError> {
        if state.spilled_dirty.contains_key(&block_index) {
            return Ok(ReadBlockAction::Wait(WaitReason::SpilledDirtyFlush));
        }

        match self.prepare_resident_slot_for_insert(state)? {
            PrepareInsertResult::Reserved => {
                state.resident.insert_loading_placeholder(
                    block_index,
                    valid_len,
                    LoadState::LoadingRemote,
                )?;
                Ok(ReadBlockAction::LoadRemote {
                    block_index,
                    block_base,
                })
            }
            PrepareInsertResult::WriteDirtyVictimSnapshot(reservation) => {
                Ok(ReadBlockAction::WriteDirtyVictimSnapshot(reservation))
            }
            PrepareInsertResult::Wait(reason) => Ok(ReadBlockAction::Wait(reason)),
        }
    }

    fn prepare_write_miss(
        &self,
        state: &mut CacheState,
        block_index: u64,
        block_base: u64,
        patch_range: std::ops::Range<usize>,
        patch_slice: &[u8],
        valid_len: usize,
    ) -> Result<WriteBlockAction, CacheError> {
        if state.spilled_dirty.contains_key(&block_index) {
            return Ok(WriteBlockAction::Wait(WaitReason::SpilledDirtyFlush));
        }

        match self.prepare_resident_slot_for_insert(state)? {
            PrepareInsertResult::Reserved => {
                state.resident.insert_loading_placeholder(
                    block_index,
                    valid_len,
                    LoadState::LoadingRemote,
                )?;
                state
                    .resident
                    .enqueue_pending_patch(block_index, patch_range, patch_slice)?;
                Ok(WriteBlockAction::LoadRemote {
                    block_index,
                    block_base,
                })
            }
            PrepareInsertResult::WriteDirtyVictimSnapshot(reservation) => {
                Ok(WriteBlockAction::WriteDirtyVictimSnapshot(reservation))
            }
            PrepareInsertResult::Wait(reason) => Ok(WriteBlockAction::Wait(reason)),
        }
    }

    fn prepare_resident_slot_for_insert(
        &self,
        state: &mut CacheState,
    ) -> Result<PrepareInsertResult, CacheError> {
        let victim_block_index = match state.resident.select_insert_victim() {
            Some(block_index) => block_index,
            None => return Ok(PrepareInsertResult::Reserved),
        };
        if state.has_temp_op(victim_block_index) {
            return Ok(PrepareInsertResult::Wait(WaitReason::Generic));
        }
        let (load_state, has_dirty_ranges, has_pending_patches) =
            {
                let entry = state.resident.get(victim_block_index).ok_or(
                    CacheError::InvariantViolation(
                        "resident victim missing during insert preparation",
                    ),
                )?;
                (
                    entry.state.load_state,
                    !entry.state.dirty_ranges.is_empty(),
                    !entry.state.pending_patches.is_empty(),
                )
            };
        let has_resident_temp = state.has_resident_temp(victim_block_index);

        if load_state != LoadState::Ready || has_pending_patches {
            return Ok(PrepareInsertResult::Wait(WaitReason::Generic));
        }

        if !has_dirty_ranges && !has_resident_temp {
            let _ = state.resident.evict_block(victim_block_index)?.ok_or(
                CacheError::InvariantViolation(
                    "resident clean victim missing during insert eviction",
                ),
            )?;
            return Ok(PrepareInsertResult::Reserved);
        }

        if has_dirty_ranges {
            if !has_resident_temp && state.temp_live_count() >= self.config.temp_slots {
                return Ok(PrepareInsertResult::Wait(WaitReason::DirtyEvictionTempSlot));
            }
            if state.temp_in_flight_count() >= self.config.temp_slots {
                return Ok(PrepareInsertResult::Wait(WaitReason::Generic));
            }
            let data = {
                let entry = state.resident.get(victim_block_index).ok_or(
                    CacheError::InvariantViolation(
                        "resident dirty victim missing during temp spill reservation",
                    ),
                )?;
                entry.data.to_vec()
            };
            let replaced = state
                .active_temp_ops
                .insert(victim_block_index, TempOpKind::SnapshotWrite);
            debug_assert!(replaced.is_none());
            #[cfg(any(test, feature = "test-hooks"))]
            {
                self.deps
                    .temp_concurrency()
                    .record_in_flight(state.temp_in_flight_count());
                self.deps
                    .temp_concurrency()
                    .record_live(state.temp_live_count());
            }
            return Ok(PrepareInsertResult::WriteDirtyVictimSnapshot(
                TempWriteReservation {
                    block_index: victim_block_index,
                    data,
                },
            ));
        }

        let evicted = state.resident.evict_block(victim_block_index)?.ok_or(
            CacheError::InvariantViolation("resident temp-backed victim missing during spill eviction"),
        )?;
        let removed_temp = state.resident_temp.remove(&victim_block_index);
        debug_assert_eq!(removed_temp, Some(ResidentTemp));
        let replaced = state.spilled_dirty.insert(
            victim_block_index,
            SpilledDirty {
                valid_len: evicted.entry.state.valid_len,
            },
        );
        if replaced.is_some() {
            return Err(CacheError::InvariantViolation(
                "spilled dirty block already exists during spill eviction",
            ));
        }

        Ok(PrepareInsertResult::Reserved)
    }

    fn should_wait_for_resident_temp_op(&self, state: &CacheState, block_index: u64) -> bool {
        matches!(
            state.active_temp_ops.get(&block_index),
            Some(TempOpKind::SnapshotWrite)
        )
    }

    fn record_resident_hit(
        &self,
        state: &mut CacheState,
        block_index: u64,
    ) -> Result<(), CacheError> {
        let queue_ref = match state.resident.get(block_index) {
            Some(entry) => entry.state.queue_ref,
            None => return Ok(()),
        };
        if matches!(queue_ref, QueueRef::Fifo(_)) {
            if let Some(victim_block_index) = state.resident.select_promotion_victim() {
                if state.has_resident_temp(victim_block_index) || state.has_temp_op(victim_block_index)
                {
                    return Ok(());
                }
            }
        }

        let _ = state.resident.record_hit(block_index)?;
        Ok(())
    }

    fn write_dirty_victim_snapshot(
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

    fn finish_dirty_victim_snapshot(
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

        let evicted = state
            .resident
            .evict_block(reservation.block_index)?
            .ok_or(CacheError::InvariantViolation(
                "resident dirty victim missing during spill finalize",
            ))?;
        let _ = state.resident_temp.remove(&reservation.block_index);
        let replaced = state.spilled_dirty.insert(
            reservation.block_index,
            SpilledDirty {
                valid_len: evicted.entry.state.valid_len,
            },
        );
        if replaced.is_some() {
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

impl<R> Drop for Cache<R> {
    fn drop(&mut self) {
        {
            let mut state = self.state.lock().unwrap();
            state.stop_requested = true;
        }
        self.state_changed.notify_all();
        let workers = std::mem::take(&mut *self.workers.lock().unwrap());
        for worker in workers {
            let _ = worker.join();
        }
    }
}
