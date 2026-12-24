mod list;

use std::collections::HashMap;
use std::ops::Range;

use list::{IndexedList, ListNodeId};

use crate::CacheFault;
#[cfg(any(test, feature = "test-hooks"))]
use crate::test_support::{
    LoadStateSnapshot, QueueKindSnapshot, ResidentBlockSnapshot, ResidentSnapshot,
};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum QueueRef {
    Fifo(ListNodeId),
    Lru(ListNodeId),
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum LoadState {
    LoadingRemote,
    Ready,
}

#[derive(Debug, Clone, PartialEq, Eq)]
struct BlockState {
    pub(crate) queue_ref: QueueRef,
    pub(crate) load_state: LoadState,
    pub(crate) dirty_ranges: Vec<Range<usize>>,
    pub(crate) valid_len: usize,
}

#[derive(Debug, Clone, PartialEq, Eq)]
struct BlockEntry {
    pub(crate) data: Box<[u8]>,
    pub(crate) state: BlockState,
}

impl BlockEntry {
    fn new_loading(queue_ref: QueueRef, load_state: LoadState, valid_len: usize) -> Self {
        Self {
            data: Box::default(),
            state: BlockState {
                queue_ref,
                load_state,
                dirty_ranges: Vec::new(),
                valid_len,
            },
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) struct EvictedBlock {
    pub(crate) block_index: u64,
    entry: BlockEntry,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) struct TouchResult {
    pub(crate) promoted: bool,
    pub(crate) evicted: Option<EvictedBlock>,
}

#[derive(Debug)]
pub(crate) struct TwoQueueResident {
    block_size: usize,
    fifo_capacity: usize,
    lru_capacity: usize,
    blocks: HashMap<u64, BlockEntry>,
    fifo: IndexedList,
    lru: IndexedList,
}

pub(crate) enum Admission {
    Reserved,
    Loading,
    Dirty(u64),
}

impl TwoQueueResident {
    pub(crate) fn load_state(&self, index: u64) -> Option<LoadState> {
        self.get(index).map(|entry| entry.state.load_state)
    }

    pub(crate) fn blocks_bypass(&self, index: u64) -> bool {
        self.get(index).is_some_and(|entry| {
            entry.state.load_state != LoadState::Ready || !entry.state.dirty_ranges.is_empty()
        })
    }

    pub(crate) fn reserve_load(&mut self, index: u64) -> Result<Admission, CacheFault> {
        if let Some(victim) = self.select_insert_victim() {
            let entry = self
                .get(victim)
                .ok_or(CacheFault::InvariantViolation("missing FIFO victim"))?;
            if entry.state.load_state != LoadState::Ready {
                return Ok(Admission::Loading);
            }
            if !entry.state.dirty_ranges.is_empty() {
                return Ok(Admission::Dirty(victim));
            }
            self.evict_block(victim)?;
        }
        self.insert_loading_placeholder(index, self.block_size, LoadState::LoadingRemote)?;
        Ok(Admission::Reserved)
    }

    pub(crate) fn copy_ready(
        &self,
        touched: &crate::touched::TouchedBlock,
        buffer: &mut [u8],
    ) -> Result<(), CacheFault> {
        let entry = self
            .get(touched.block_index)
            .ok_or(CacheFault::InvariantViolation("missing ready block"))?;
        debug_assert_eq!(entry.state.load_state, LoadState::Ready);
        touched.copy_from_block(&entry.data, buffer)
    }

    pub(crate) fn dirty_ranges(
        &self,
        index: u64,
        base: u64,
    ) -> Result<impl Iterator<Item = (u64, &[u8])> + Clone, CacheFault> {
        let entry = self
            .get(index)
            .ok_or(CacheFault::InvariantViolation("missing dirty block"))?;
        debug_assert!(!entry.state.dirty_ranges.is_empty());
        Ok(entry
            .state
            .dirty_ranges
            .iter()
            .map(move |range| (base + range.start as u64, &entry.data[range.clone()])))
    }

    pub(crate) fn new(fifo_capacity: usize, lru_capacity: usize, block_size: usize) -> Self {
        Self {
            block_size,
            fifo_capacity,
            lru_capacity,
            blocks: HashMap::new(),
            fifo: IndexedList::default(),
            lru: IndexedList::default(),
        }
    }

    #[cfg(test)]
    pub(crate) fn len(&self) -> usize {
        self.blocks.len()
    }

    fn get(&self, block_index: u64) -> Option<&BlockEntry> {
        self.blocks.get(&block_index)
    }

    pub(crate) fn is_quiescent(&self) -> bool {
        self.blocks.values().all(|entry| {
            entry.state.load_state == LoadState::Ready && entry.state.dirty_ranges.is_empty()
        })
    }

    pub(crate) fn dirty_block_indices(&self) -> impl Iterator<Item = u64> + '_ {
        self.blocks.iter().filter_map(|(&block_index, entry)| {
            (!entry.state.dirty_ranges.is_empty()).then_some(block_index)
        })
    }

    pub(crate) fn has_dirty_blocks(&self) -> bool {
        self.blocks
            .values()
            .any(|entry| !entry.state.dirty_ranges.is_empty())
    }

    fn insert_loading_placeholder(
        &mut self,
        block_index: u64,
        valid_len: usize,
        load_state: LoadState,
    ) -> Result<(), CacheFault> {
        self.validate_loading_insert(block_index, valid_len)?;
        if self.fifo.len() == self.fifo_capacity {
            return Err(CacheFault::InvariantViolation(
                "fifo must have free capacity before inserting loading placeholder",
            ));
        }

        let node = self.fifo.push_back(block_index);
        let entry = BlockEntry::new_loading(QueueRef::Fifo(node), load_state, valid_len);
        let replaced = self.blocks.insert(block_index, entry);
        debug_assert!(replaced.is_none());
        Ok(())
    }

    /// 直接把一整块 clean 数据插入 FIFO，用于 readahead 顺带填充。
    ///
    /// 只在 FIFO 还有空位且块不存在时插入；不驱逐任何块，保持 readahead 是
    /// 机会性预取，不改变正常准入顺序。
    pub(crate) fn try_insert_ready(
        &mut self,
        block_index: u64,
        data: &[u8],
    ) -> Result<bool, CacheFault> {
        if self.blocks.contains_key(&block_index) {
            return Ok(false);
        }
        if self.fifo.len() == self.fifo_capacity {
            return Ok(false);
        }
        if data.len() != self.block_size {
            return Err(CacheFault::InvalidBlockDataLength {
                expected: self.block_size,
                actual: data.len(),
            });
        }

        let node = self.fifo.push_back(block_index);
        self.blocks.insert(
            block_index,
            BlockEntry {
                data: data.into(),
                state: BlockState {
                    queue_ref: QueueRef::Fifo(node),
                    load_state: LoadState::Ready,
                    dirty_ranges: Vec::new(),
                    valid_len: self.block_size,
                },
            },
        );
        Ok(true)
    }

    pub(crate) fn finish_remote_load(
        &mut self,
        block_index: u64,
        data: Vec<u8>,
    ) -> Result<(), CacheFault> {
        if data.len() != self.block_size {
            return Err(CacheFault::InvalidBlockDataLength {
                expected: self.block_size,
                actual: data.len(),
            });
        }

        let entry = self
            .blocks
            .get_mut(&block_index)
            .ok_or(CacheFault::InvariantViolation(
                "loading resident block missing during load completion",
            ))?;
        if !matches!(entry.state.load_state, LoadState::LoadingRemote) {
            return Err(CacheFault::InvariantViolation(
                "resident block load completion requires loading state",
            ));
        }

        entry.data = data.into_boxed_slice();
        entry.state.load_state = LoadState::Ready;
        Ok(())
    }

    pub(crate) fn patch_ready_block(
        &mut self,
        block_index: u64,
        range: Range<usize>,
        data: &[u8],
    ) -> Result<(), CacheFault> {
        let entry = self
            .blocks
            .get_mut(&block_index)
            .ok_or(CacheFault::InvariantViolation(
                "ready resident block missing during patch",
            ))?;
        if entry.state.load_state != LoadState::Ready {
            return Err(CacheFault::InvariantViolation(
                "resident block patch requires ready state",
            ));
        }

        Self::apply_patch(entry, range, data)
    }

    pub(crate) fn abort_remote_load(&mut self, block_index: u64) -> Result<(), CacheFault> {
        let load_state = self
            .blocks
            .get(&block_index)
            .map(|entry| entry.state.load_state)
            .ok_or(CacheFault::InvariantViolation(
                "loading resident block missing during load rollback",
            ))?;
        if !matches!(load_state, LoadState::LoadingRemote) {
            return Err(CacheFault::InvariantViolation(
                "resident block load rollback requires loading state",
            ));
        }

        let _ = self
            .evict_block(block_index)?
            .ok_or(CacheFault::InvariantViolation(
                "loading resident block missing during queue rollback",
            ))?;
        Ok(())
    }

    pub(crate) fn clear_dirty_ranges(&mut self, block_index: u64) -> Result<(), CacheFault> {
        let entry = self
            .blocks
            .get_mut(&block_index)
            .ok_or(CacheFault::InvariantViolation(
                "resident block missing during dirty clear",
            ))?;
        if entry.state.load_state != LoadState::Ready {
            return Err(CacheFault::InvariantViolation(
                "dirty clear requires ready resident block",
            ));
        }

        entry.state.dirty_ranges.clear();
        Ok(())
    }

    pub(crate) fn record_hit(
        &mut self,
        block_index: u64,
    ) -> Result<Option<TouchResult>, CacheFault> {
        let (queue_ref, load_state) = match self.blocks.get(&block_index) {
            Some(entry) => (entry.state.queue_ref, entry.state.load_state),
            None => return Ok(None),
        };
        if load_state != LoadState::Ready {
            return Err(CacheFault::InvariantViolation(
                "resident hit recorded before block became ready",
            ));
        }

        match queue_ref {
            QueueRef::Fifo(node) => {
                if self.lru.len() == self.lru_capacity
                    && !self.can_evict_lru_head_for_promotion()?
                {
                    return Ok(Some(TouchResult {
                        promoted: false,
                        evicted: None,
                    }));
                }

                let removed = self
                    .fifo
                    .remove(node)
                    .ok_or(CacheFault::InvariantViolation(
                        "fifo node missing during promotion",
                    ))?;
                if removed != block_index {
                    return Err(CacheFault::InvariantViolation(
                        "fifo node value mismatch during promotion",
                    ));
                }

                let evicted = if self.lru.len() == self.lru_capacity {
                    self.evict_lru_head()?
                } else {
                    None
                };

                let new_node = self.lru.push_back(block_index);
                self.blocks.get_mut(&block_index).unwrap().state.queue_ref =
                    QueueRef::Lru(new_node);

                Ok(Some(TouchResult {
                    promoted: true,
                    evicted,
                }))
            }
            QueueRef::Lru(node) => {
                if !self.lru.move_to_back(node) {
                    return Err(CacheFault::InvariantViolation(
                        "lru node missing during hit refresh",
                    ));
                }

                Ok(Some(TouchResult {
                    promoted: false,
                    evicted: None,
                }))
            }
        }
    }

    fn select_insert_victim(&self) -> Option<u64> {
        if self.fifo.len() < self.fifo_capacity {
            return None;
        }

        self.fifo.front_value()
    }

    #[cfg(test)]
    fn select_promotion_victim(&self) -> Option<u64> {
        if self.lru.len() < self.lru_capacity {
            return None;
        }

        self.lru.front_value()
    }

    pub(crate) fn dirty_candidates(&self) -> Vec<u64> {
        let mut blocks: Vec<_> = self.dirty_block_indices().collect();
        blocks.sort_unstable();
        blocks
    }

    fn evict_block(&mut self, block_index: u64) -> Result<Option<EvictedBlock>, CacheFault> {
        let queue_ref = match self.blocks.get(&block_index) {
            Some(entry) => entry.state.queue_ref,
            None => return Ok(None),
        };

        match queue_ref {
            QueueRef::Fifo(node) => {
                let removed = self
                    .fifo
                    .remove(node)
                    .ok_or(CacheFault::InvariantViolation(
                        "fifo node missing during block eviction",
                    ))?;
                if removed != block_index {
                    return Err(CacheFault::InvariantViolation(
                        "fifo node value mismatch during block eviction",
                    ));
                }
            }
            QueueRef::Lru(node) => {
                let removed = self.lru.remove(node).ok_or(CacheFault::InvariantViolation(
                    "lru node missing during block eviction",
                ))?;
                if removed != block_index {
                    return Err(CacheFault::InvariantViolation(
                        "lru node value mismatch during block eviction",
                    ));
                }
            }
        }

        let entry = self
            .blocks
            .remove(&block_index)
            .ok_or(CacheFault::InvariantViolation(
                "resident block missing after queue removal",
            ))?;
        Ok(Some(EvictedBlock { block_index, entry }))
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub(crate) fn debug_snapshot(&self) -> ResidentSnapshot {
        let mut blocks = self
            .blocks
            .iter()
            .map(|(&block_index, entry)| ResidentBlockSnapshot {
                block_index,
                queue: QueueKindSnapshot::from(entry.state.queue_ref),
                load_state: LoadStateSnapshot::from(entry.state.load_state),
                dirty_ranges: entry.state.dirty_ranges.clone(),
                valid_len: entry.state.valid_len,
            })
            .collect::<Vec<_>>();
        blocks.sort_by_key(|block| block.block_index);

        ResidentSnapshot {
            fifo_order: self.fifo.values_from_head(),
            lru_order: self.lru.values_from_head(),
            blocks,
        }
    }

    #[cfg(test)]
    fn fifo_values(&self) -> Vec<u64> {
        self.fifo.values_from_head()
    }

    #[cfg(test)]
    fn lru_values(&self) -> Vec<u64> {
        self.lru.values_from_head()
    }

    fn validate_loading_insert(
        &self,
        block_index: u64,
        valid_len: usize,
    ) -> Result<(), CacheFault> {
        if self.blocks.contains_key(&block_index) {
            return Err(CacheFault::ResidentBlockAlreadyExists { block_index });
        }

        self.validate_valid_len(valid_len)
    }

    fn validate_valid_len(&self, valid_len: usize) -> Result<(), CacheFault> {
        if valid_len == 0 || valid_len > self.block_size {
            return Err(CacheFault::InvalidValidLength {
                valid_len,
                block_size: self.block_size,
            });
        }

        Ok(())
    }

    fn can_evict_lru_head_for_promotion(&self) -> Result<bool, CacheFault> {
        let block_index = self
            .lru
            .front_value()
            .ok_or(CacheFault::InvariantViolation(
                "lru missing head while promotion path reports full",
            ))?;
        let entry = self
            .blocks
            .get(&block_index)
            .ok_or(CacheFault::InvariantViolation(
                "resident block missing for lru promotion victim",
            ))?;
        Ok(entry.state.load_state == LoadState::Ready && entry.state.dirty_ranges.is_empty())
    }

    fn evict_lru_head(&mut self) -> Result<Option<EvictedBlock>, CacheFault> {
        let block_index = match self.lru.pop_front() {
            Some(block_index) => block_index,
            None => return Ok(None),
        };

        let entry = self
            .blocks
            .remove(&block_index)
            .ok_or(CacheFault::InvariantViolation(
                "resident block missing after lru head eviction",
            ))?;
        Ok(Some(EvictedBlock { block_index, entry }))
    }

    fn apply_patch(
        entry: &mut BlockEntry,
        range: Range<usize>,
        data: &[u8],
    ) -> Result<(), CacheFault> {
        Self::validate_patch(&range, data.len(), entry.data.len())?;
        entry.data[range.clone()].copy_from_slice(data);
        // 始终保留有序、非相邻区间；重复改写同一字节不增长元数据。
        let ranges = &mut entry.state.dirty_ranges;
        let first = ranges.partition_point(|old| old.end < range.start);
        let end = ranges.partition_point(|old| old.start <= range.end);
        if first == end {
            ranges.insert(first, range);
        } else {
            ranges[first] =
                ranges[first].start.min(range.start)..ranges[end - 1].end.max(range.end);
            ranges.drain(first + 1..end);
        }
        Ok(())
    }

    fn validate_patch(
        range: &Range<usize>,
        data_len: usize,
        block_len: usize,
    ) -> Result<(), CacheFault> {
        if range.start > range.end || range.end > block_len {
            return Err(CacheFault::InvariantViolation(
                "resident patch range exceeds block bounds",
            ));
        }
        if data_len != range.end - range.start {
            return Err(CacheFault::InvariantViolation(
                "resident patch data length does not match range",
            ));
        }

        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::{LoadState, QueueRef, TwoQueueResident};

    fn resident(fifo_capacity: usize, lru_capacity: usize) -> TwoQueueResident {
        TwoQueueResident::new(fifo_capacity, lru_capacity, 8)
    }

    fn block(fill: u8) -> Vec<u8> {
        vec![fill; 8]
    }

    fn insert_ready(
        resident: &mut TwoQueueResident,
        block_index: u64,
        data: Vec<u8>,
        valid_len: usize,
    ) {
        resident
            .insert_loading_placeholder(block_index, valid_len, LoadState::LoadingRemote)
            .unwrap();
        resident.finish_remote_load(block_index, data).unwrap();
    }

    fn begin_loading(resident: &mut TwoQueueResident, block_index: u64, valid_len: usize) {
        resident
            .insert_loading_placeholder(block_index, valid_len, LoadState::LoadingRemote)
            .unwrap();
    }

    #[test]
    fn insert_ready_puts_new_block_into_fifo() {
        let mut resident = resident(2, 2);
        insert_ready(&mut resident, 7, block(7), 8);

        assert_eq!(resident.fifo_values(), vec![7]);
        assert!(resident.lru_values().is_empty());
        assert_eq!(resident.len(), 1);

        let entry = resident.get(7).unwrap();
        assert_eq!(entry.state.load_state, LoadState::Ready);
        assert_eq!(entry.state.valid_len, 8);
        assert!(entry.state.dirty_ranges.is_empty());
        assert!(matches!(entry.state.queue_ref, QueueRef::Fifo(_)));
    }

    #[test]
    fn fifo_hit_promotes_block_to_lru() {
        let mut resident = resident(2, 2);
        insert_ready(&mut resident, 7, block(7), 8);

        let result = resident.record_hit(7).unwrap().unwrap();
        assert!(result.evicted.is_none());
        assert!(result.promoted);
        assert!(resident.fifo_values().is_empty());
        assert_eq!(resident.lru_values(), vec![7]);
        assert!(matches!(
            resident.get(7).unwrap().state.queue_ref,
            QueueRef::Lru(_)
        ));
    }

    #[test]
    fn lru_hit_moves_block_to_tail() {
        let mut resident = resident(2, 2);
        insert_ready(&mut resident, 1, block(1), 8);
        resident.record_hit(1).unwrap();
        insert_ready(&mut resident, 2, block(2), 8);
        resident.record_hit(2).unwrap();

        assert_eq!(resident.lru_values(), vec![1, 2]);
        let result = resident.record_hit(1).unwrap().unwrap();

        assert!(!result.promoted);
        assert!(result.evicted.is_none());
        assert_eq!(resident.lru_values(), vec![2, 1]);
    }

    #[test]
    fn inserting_after_evicting_fifo_head_reuses_capacity() {
        let mut resident = resident(2, 2);
        insert_ready(&mut resident, 1, block(1), 8);
        insert_ready(&mut resident, 2, block(2), 8);

        assert_eq!(resident.select_insert_victim(), Some(1));
        let evicted = resident.evict_block(1).unwrap().unwrap();
        assert_eq!(evicted.block_index, 1);

        insert_ready(&mut resident, 3, block(3), 8);

        assert_eq!(resident.fifo_values(), vec![2, 3]);
        assert!(resident.get(1).is_none());
        assert_eq!(resident.len(), 2);
    }

    #[test]
    fn promotion_evicts_lru_head_when_lru_is_full() {
        let mut resident = resident(2, 1);
        insert_ready(&mut resident, 1, block(1), 8);
        resident.record_hit(1).unwrap();
        insert_ready(&mut resident, 2, block(2), 8);

        assert_eq!(resident.select_promotion_victim(), Some(1));
        let result = resident.record_hit(2).unwrap().unwrap();

        assert!(result.promoted);
        assert_eq!(result.evicted.unwrap().block_index, 1);
        assert_eq!(resident.lru_values(), vec![2]);
        assert!(resident.get(1).is_none());
    }

    #[test]
    fn fifo_hit_does_not_evict_dirty_lru_head() {
        let mut resident = resident(2, 1);
        insert_ready(&mut resident, 1, block(1), 8);
        resident.record_hit(1).unwrap();
        resident.patch_ready_block(1, 0..1, &[9]).unwrap();
        insert_ready(&mut resident, 2, block(2), 8);

        let result = resident.record_hit(2).unwrap().unwrap();

        assert!(!result.promoted);
        assert!(result.evicted.is_none());
        assert_eq!(resident.fifo_values(), vec![2]);
        assert_eq!(resident.lru_values(), vec![1]);
        assert_eq!(
            &resident.get(1).unwrap().data[..],
            &[9, 1, 1, 1, 1, 1, 1, 1]
        );
    }

    #[test]
    fn promotion_does_not_copy_block_data() {
        let mut resident = resident(2, 2);
        insert_ready(&mut resident, 9, block(9), 8);
        let before_ptr = resident.get(9).unwrap().data.as_ptr();

        resident.record_hit(9).unwrap();
        let after_ptr = resident.get(9).unwrap().data.as_ptr();

        assert_eq!(before_ptr, after_ptr);
    }

    #[test]
    fn evict_block_uses_queue_ref_without_scanning() {
        let mut resident = resident(2, 2);
        insert_ready(&mut resident, 5, block(5), 8);
        resident.record_hit(5).unwrap();

        let evicted = resident.evict_block(5).unwrap().unwrap();
        assert_eq!(evicted.block_index, 5);
        assert!(resident.get(5).is_none());
        assert!(resident.fifo_values().is_empty());
        assert!(resident.lru_values().is_empty());
    }

    #[test]
    fn loading_placeholder_enters_fifo() {
        let mut resident = resident(2, 2);

        begin_loading(&mut resident, 11, 8);

        assert_eq!(resident.fifo_values(), vec![11]);
        let entry = resident.get(11).unwrap();
        assert_eq!(entry.state.load_state, LoadState::LoadingRemote);
        assert!(matches!(entry.state.queue_ref, QueueRef::Fifo(_)));
    }

    #[test]
    fn finish_remote_load_marks_placeholder_ready() {
        let mut resident = resident(2, 2);
        begin_loading(&mut resident, 4, 8);

        resident.finish_remote_load(4, block(4)).unwrap();

        let entry = resident.get(4).unwrap();
        assert_eq!(entry.state.load_state, LoadState::Ready);
        assert_eq!(&entry.data[..], &[4; 8]);
    }

    #[test]
    fn patch_ready_block_updates_data_without_copying_resident() {
        let mut resident = resident(2, 2);
        insert_ready(&mut resident, 3, block(3), 8);
        let before_ptr = resident.get(3).unwrap().data.as_ptr();

        resident.patch_ready_block(3, 1..4, &[7, 8, 9]).unwrap();

        let entry = resident.get(3).unwrap();
        assert_eq!(before_ptr, entry.data.as_ptr());
        assert_eq!(&entry.data[..], &[3, 7, 8, 9, 3, 3, 3, 3]);
        assert_eq!(entry.state.dirty_ranges, vec![1..4]);
    }

    #[test]
    fn abort_remote_load_removes_loading_placeholder() {
        let mut resident = resident(2, 2);
        begin_loading(&mut resident, 6, 8);

        resident.abort_remote_load(6).unwrap();

        assert!(resident.get(6).is_none());
        assert!(resident.fifo_values().is_empty());
    }
}
