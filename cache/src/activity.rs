#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct CacheActivitySnapshot {
    pub dirty_block_count: usize,
    pub active_temp_op_count: usize,
    pub pre_write_count: usize,
}

impl CacheActivitySnapshot {
    /// “忙”只表示还有没写到远端的脏数据。`dirty_block_count` 已经包含
    /// resident 脏块、temp 上的活数据块和 pre-write；`active_temp_op_count`
    /// 只是读临时文件的在途操作，不产生脏数据，单独为真时不能点亮徽标。
    pub fn is_busy(&self) -> bool {
        self.dirty_block_count > 0
    }
}
