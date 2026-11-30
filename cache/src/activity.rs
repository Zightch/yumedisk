#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct CacheActivitySnapshot {
    pub dirty_block_count: usize,
    pub flush_inflight_range_count: usize,
    pub pre_write_count: usize,
}

impl CacheActivitySnapshot {
    /// “忙”只表示还有没写到远端的脏数据。`dirty_block_count` 按 `block_index`
    /// 去重统计 resident 脏块、flush pending/inflight 覆盖块和 `pre_write` 元素；
    /// `flush_inflight_range_count` 只是发送中的范围数，单独为真时不能点亮徽标。
    pub fn is_busy(&self) -> bool {
        self.dirty_block_count > 0
    }
}
