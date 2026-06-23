# 使用模型

## 总规则

`BackendRust` 继续只把 `NetworkMedia` 当作一个普通 `Media`。

前台看到的接口不变：

- `read_locked(offset, buffer)`
- `write_locked(offset, data)`

缓存层不要求 `BackendRust` 改成块语义，也不要求 `DiskSession` 了解上层字节语义。

对 `rw` 路径，内部顺序固定理解为：

- 左侧接 `BackendRust`
- 先做 [touched](./touched.md)
- 再进 [orchestration](./orchestration.md) 做 resident / pre_write / temp / remote 裁决
- 真正的同步重 I/O 一律下沉到 [execution](./execution.md) 和 [worker](./worker.md)
- resident、`pre_write`、temp、自身协调状态分别落在对应组件文档

## `ro` 和 `rw`

当前模型固定分成两条路径：

- `ro`
  - 继续直通
  - 不创建缓存状态
  - 不创建 temp
  - 不启动 worker
- `rw`
  - 进入缓存路径
  - 使用 resident、temp、worker 和背压规则

这版设计只讨论 `rw` 缓存。

## 读路径

`rw` 读请求的模型是：

1. `BackendRust` 传入任意 offset 和长度
2. `cache` 先做 [touched](./touched.md)，得出当前配置块大小下的逻辑块列表
3. orchestration 对每个块优先查 [resident](./resident.md)
4. resident miss 且命中活着的 [temp](./temp.md) `spilled_dirty(Alive)` 时，直接从 temp 取整块视图，本次读不安装 resident
5. resident miss 且 temp miss，但命中 [pre_write](./pre_write.md) 时，先形成完整块视图并安装 resident
6. resident、可读 temp 和 `pre_write` 都没有时，才向 `DiskSession` 发 aligned read
7. 读到或物化出整块后，再把需要的字节区间返回给 `BackendRust`

这里有两条固定规则：

- 对内拉块时一律按整块处理，不做远端局部读
- 对外返回时仍然保留原始字节语义
- temp 不是普通读命中的必经层；它只在 `spilled_dirty(Alive)` 这类特殊 miss 分支里作为临时权威数据源出现
- 前台读即使需要 temp / remote / `pre_write` 物化，也只是排 job 并等待 reply，不自己执行 `temp/right` I/O

## 写路径

`rw` 写请求的模型是：

1. `BackendRust` 传入任意 offset 和长度
2. `cache` 先做 [touched](./touched.md)，得出当前配置块大小下的逻辑块列表
3. 命中 [resident](./resident.md) 时，直接在 resident 块上打 patch
4. resident miss 且命中活着的 [temp](./temp.md) `spilled_dirty(Alive)` 时，先从 temp 取完整块，再安装 resident 并应用 patch
5. resident miss 且 authoritative temp miss 时，先把局部写合并进 [pre_write](./pre_write.md)
6. 若 `pre_write` 已经补满整块，优先尝试 `pre_write -> temp`；不足整块则继续停留在 `pre_write`
7. 只有 `pre_write` 读物化、到龄 drain、容量回收或 temp hit 安装 resident 时，才需要形成完整块视图
8. patch 完成后，数据要么停留在 resident dirty，要么停留在 `pre_write`，要么已进入 authoritative temp
9. 远端发送由 [worker runtime](./worker.md) 后续 flush 推进

这版固定不允许“构造一个不完整块再直接远端写”。

也就是说：

- partial write 仍然可以对外暴露
- 但缓存右侧仍然只处理规范整块
- 是否立刻形成完整块，当前由 resident / temp / `pre_write` 三层裁决

## 后续性能回归

更细的性能回归口径见 [性能指标](./perf.md)。

## 与 `BackendRust` 的配合

这层仍然遵守当前 `BackendRust` 运行时的边界：

- 读路径里，`BackendRust` 先读 `Media`，再叠加它自己的 staging overlay
- 写路径里，AppKernel 的写碎片仍然先留在 `BackendRust staging`
- `cache` 实际看到的是 staging commit 之后的正式 `write_locked()`

所以 `cache` 不需要直接接半包写碎片，只需要处理已经进入 `Media` 边界的正式读写。

## 写成功的语义

引入缓存后，`write_locked()` 成功的含义会收窄为：

- 本地缓存已经接受这次写

它不再等价于：

- 远端已经确认这次写

这也是当前缓存模型和原始直通模型最大的语义区别。
