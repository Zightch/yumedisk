#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct CacheActivitySnapshot {
    pub dirty_block_count: usize,
    pub active_temp_op_count: usize,
    pub pre_write_count: usize,
}

impl CacheActivitySnapshot {
    /// “忙”只表示还有没写到远端的脏数据。`dirty_block_count` 按 `block_index`
    /// 去重统计 resident 脏块、`Alive temp` 块和 `pre_write` 元素；
    /// `active_temp_op_count` 只是 temp 操作数，不产生脏数据，单独为真时不能点亮徽标。
    pub fn is_busy(&self) -> bool {
        self.dirty_block_count > 0
    }
}
