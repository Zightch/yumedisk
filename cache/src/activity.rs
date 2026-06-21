#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct CacheActivitySnapshot {
    pub dirty_block_count: usize,
    pub active_temp_op_count: usize,
    pub pre_write_count: usize,
}

impl CacheActivitySnapshot {
    pub fn is_busy(&self) -> bool {
        self.dirty_block_count > 0 || self.active_temp_op_count > 0 || self.pre_write_count > 0
    }
}
