use std::ops::Range;

use crate::{CacheError, CacheFault};

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) struct TouchedLayout {
    block_size_bytes: u32,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) struct TouchedBlock {
    pub(crate) block_index: u64,
    pub(crate) block_base: u64,
    pub(crate) block_offset: usize,
    pub(crate) buffer_offset: usize,
    pub(crate) valid_len: usize,
}

impl TouchedLayout {
    pub(crate) fn new(block_size_bytes: u32) -> Self {
        Self { block_size_bytes }
    }

    pub(crate) fn block_size_u64(&self) -> u64 {
        u64::from(self.block_size_bytes)
    }

    pub(crate) fn block_size_usize(&self) -> usize {
        self.block_size_bytes as usize
    }

    pub(crate) fn block_index(&self, offset: u64) -> u64 {
        offset / self.block_size_u64()
    }

    pub(crate) fn block_base(&self, index: u64) -> Result<u64, CacheFault> {
        index
            .checked_mul(self.block_size_u64())
            .ok_or(CacheFault::ArithmeticOverflow("block_base"))
    }

    pub(crate) fn touched_blocks(
        &self,
        offset: u64,
        length: usize,
    ) -> Result<Vec<TouchedBlock>, CacheError> {
        if length == 0 {
            return Ok(Vec::new());
        }

        let invalid = CacheError::InvalidRange { offset, length };
        let end = offset
            .checked_add(length as u64)
            .ok_or_else(|| invalid.clone())?;
        let first = self.block_index(offset);
        let last = self.block_index(end - 1);
        // resident 与预取按整块寻址，入口同时检查最后一块的尾偏移。
        self.block_base(last)?
            .checked_add(self.block_size_u64())
            .ok_or(invalid)?;
        let mut blocks = Vec::with_capacity((last - first + 1) as usize);
        let mut buffer_offset = 0;
        for block_index in first..=last {
            let block_base = self.block_base(block_index)?;
            let block_offset = offset.saturating_sub(block_base) as usize;
            let valid_len = (length - buffer_offset).min(self.block_size_usize() - block_offset);
            blocks.push(TouchedBlock {
                block_index,
                block_base,
                block_offset,
                buffer_offset,
                valid_len,
            });
            buffer_offset += valid_len;
        }

        debug_assert_eq!(buffer_offset, length);
        Ok(blocks)
    }
}

impl TouchedBlock {
    pub(crate) fn block_range(&self) -> Range<usize> {
        self.block_offset..self.block_offset + self.valid_len
    }

    pub(crate) fn buffer_range(&self) -> Range<usize> {
        self.buffer_offset..self.buffer_offset + self.valid_len
    }

    pub(crate) fn copy_from_block(
        &self,
        block: &[u8],
        buffer: &mut [u8],
    ) -> Result<(), CacheFault> {
        let block_end = self.block_offset + self.valid_len;
        if block.len() < block_end {
            return Err(CacheFault::BufferTooSmall {
                context: "block read slice",
                expected: block_end,
                actual: block.len(),
            });
        }

        let buffer_end = self.buffer_offset + self.valid_len;
        if buffer.len() < buffer_end {
            return Err(CacheFault::BufferTooSmall {
                context: "request read buffer",
                expected: buffer_end,
                actual: buffer.len(),
            });
        }

        buffer[self.buffer_range()].copy_from_slice(&block[self.block_range()]);
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::TouchedLayout;
    use crate::CacheError;

    #[test]
    fn touched_blocks_returns_empty_for_zero_length_request() {
        let layout = TouchedLayout::new(32);
        assert_eq!(layout.touched_blocks(7, 0).unwrap(), Vec::new());
    }

    #[test]
    fn touched_blocks_maps_single_block_request() {
        let layout = TouchedLayout::new(32);
        let blocks = layout.touched_blocks(5, 7).unwrap();
        assert_eq!(blocks.len(), 1);
        assert_eq!(blocks[0].block_index, 0);
        assert_eq!(blocks[0].block_base, 0);
        assert_eq!(blocks[0].block_offset, 5);
        assert_eq!(blocks[0].buffer_offset, 0);
        assert_eq!(blocks[0].valid_len, 7);
    }

    #[test]
    fn touched_blocks_maps_cross_block_request_in_order() {
        let layout = TouchedLayout::new(32);
        let blocks = layout.touched_blocks(28, 40).unwrap();
        assert_eq!(blocks.len(), 3);

        assert_eq!(blocks[0].block_index, 0);
        assert_eq!(blocks[0].block_base, 0);
        assert_eq!(blocks[0].block_offset, 28);
        assert_eq!(blocks[0].buffer_offset, 0);
        assert_eq!(blocks[0].valid_len, 4);

        assert_eq!(blocks[1].block_index, 1);
        assert_eq!(blocks[1].block_base, 32);
        assert_eq!(blocks[1].block_offset, 0);
        assert_eq!(blocks[1].buffer_offset, 4);
        assert_eq!(blocks[1].valid_len, 32);

        assert_eq!(blocks[2].block_index, 2);
        assert_eq!(blocks[2].block_base, 64);
        assert_eq!(blocks[2].block_offset, 0);
        assert_eq!(blocks[2].buffer_offset, 36);
        assert_eq!(blocks[2].valid_len, 4);
    }

    #[test]
    fn touched_blocks_rejects_overflowing_request_end() {
        let layout = TouchedLayout::new(32);
        let error = layout.touched_blocks(u64::MAX - 3, 8).unwrap_err();
        assert_eq!(
            error,
            CacheError::InvalidRange {
                offset: u64::MAX - 3,
                length: 8,
            }
        );
    }

    #[test]
    fn touched_block_copy_from_block_uses_mapped_ranges() {
        let layout = TouchedLayout::new(16);
        let block = (0u8..16).collect::<Vec<_>>();
        let mut buffer = [0u8; 10];
        let touched = layout.touched_blocks(3, 10).unwrap();

        touched[0].copy_from_block(&block, &mut buffer).unwrap();
        assert_eq!(&buffer[..], &[3, 4, 5, 6, 7, 8, 9, 10, 11, 12]);
    }
}
