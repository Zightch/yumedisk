# 缓存策略

当前固定策略：

- resident 使用 `2Q = FIFO + LRU`
- dirty 数据离开 resident 前必须先落 temp
- clean eviction 直接丢弃
- spilled dirty 再次被前台碰到时，固定收成 wait-for-flush
- miss 需要 dirty eviction 且 temp 已满时，前台请求必须阻塞
