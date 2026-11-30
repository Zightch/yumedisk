# 使用模型

## 总规则

`BackendRust` 继续只把 `NetworkMedia` 当作一个普通 `Media`。

前台接口不变：

- `read_locked(offset, buffer)`
- `write_locked(offset, data)`

缓存层不要求 `BackendRust` 改成块语义，也不要求 `DiskSession` 了解上层字节语义。

对 `rw` 路径，内部顺序固定理解为：

- 左侧接 `BackendRust`
- 先做 [touched](./touched.md)
- 再进 [orchestration](./orchestration.md) 做旁路 / resident / pre_write / flush / remote 裁决
- 真正的同步重 I/O 一律下沉到 [execution](./execution.md) 和 [worker](./worker.md)
- resident、`pre_write`、flush 分别落在对应组件文档

## `ro` 和 `rw`

- `ro`：继续直通，不创建缓存状态，不启动 worker。
- `rw`：进入缓存路径，使用 resident、pre_write、flush 和背压规则。

这版设计只讨论 `rw` 缓存。

## 读路径

1. `BackendRust` 传入任意 offset 和长度。
2. `cache` 先做 [touched](./touched.md)，得出逻辑块列表。
3. 若长度达到 `large_read_bypass_bytes`，且没有 resident 脏块 / pre_write / flush 覆盖，
   直接 `right.read_at`，不进入缓存。
4. 否则逐块按 [resident](./resident.md) -> [pre_write](./pre_write.md) -> [flush](./flush.md) -> 远端 裁决。
5. resident ready 直接 copy；resident loading 等待。
6. `pre_write` 命中时形成完整块视图并安装 resident。
7. flush 命中时 overlay pending/inflight，只对缺口读远端。
8. 都没有时才向 `DiskSession` 读远端块。
9. 连续读（`offset == last_read_end` 且从块起点开始）触发 readahead，
   一次拉取 32 KiB（上限 64 KiB），并把后续完整块机会性插入 resident。

固定规则：

- readahead 只服务连续单块读，随机读和 stride 读不预取。
- large read 旁路不插入 resident、不触发 readahead、不改变容量。
- large read 与左侧脏数据重叠时整笔回 cache 路径，保证读到最新数据。
- 前台读只排 job 并等待 reply，不自己执行 right I/O。

## 写路径

1. `BackendRust` 传入任意 offset 和长度。
2. `cache` 先做 [touched](./touched.md)。
3. 若长度达到 `large_write_bypass_bytes`，且不覆盖 resident / pre_write：
   直接提交 [flush](./flush.md)，不产生块状态。
4. 命中 [resident](./resident.md) 时直接 patch。
5. resident miss 且 flush miss 时进入 [pre_write](./pre_write.md) 合并局部写。
6. `pre_write` 满整块、TTL 到期或容量压力时，把 covered ranges 提交 flush。
7. flush 覆盖该块且需要安装 resident 时，先拼出最新块再安装。
8. 写入成功后，数据停留在 resident dirty、`pre_write` 或 flush pending/inflight。
9. 远端发送由 [worker runtime](./worker.md) 推进。

固定规则：

- 远端写只有一个出口：flush send worker。
- partial write 仍然可以对外暴露，但交给远端的写可以是不对齐范围。
- large write 与 resident/pre-write 重叠时回普通 cache 路径，避免留下旧 clean 页。
- large write 与 flush pending/inflight 重叠时由 flush 合并或阻塞。

## 后续性能回归

见 [性能指标](./perf.md)。

## 与 `BackendRust` 的配合

- 读路径里，`BackendRust` 先读 `Media`，再叠加自己的 staging overlay。
- 写路径里，AppKernel 的写碎片仍然先留在 `BackendRust staging`。
- `cache` 实际看到的是 staging commit 之后的 `write_locked()`。

## 写成功的语义

`write_locked()` 成功只表示：

- 本地缓存已经接受这次写

它不表示远端已经确认。flush 负责最终写回远端。
