# 使用模型

## 总规则

`BackendRust` 继续只把 `NetworkMedia` 当作一个普通 `Media`。

前台看到的接口不变：

- `read_locked(offset, buffer)`
- `write_locked(offset, data)`

缓存层不要求 `BackendRust` 改成块语义，也不要求 `DiskSession` 了解上层字节语义。

对 `rw` 路径，内部顺序固定理解为：

- 左侧接 `BackendRust`
- 先做触达块计算
- 再进 resident 裁决
- temp 主要服务 dirty snapshot / spill / flush；但 resident miss 命中活着的 `spilled_dirty` 时，也会临时参与 miss 裁决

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
2. `cache` 先做触达块计算，得出当前配置块大小下的逻辑块列表
3. 对每个块优先查 resident
4. resident miss 且命中活着的 `spilled_dirty` 时，直接从 temp 取整块视图，本次读不安装 resident
5. resident 和可读 temp 都没有时，才向 `DiskSession` 发 aligned read
6. 读到整块后，再把需要的字节区间返回给 `BackendRust`

这里有两条固定规则：

- 对内拉块时一律按整块处理，不做远端局部读
- 对外返回时仍然保留原始字节语义
- temp 不是普通读命中的必经层；它只在 `spilled_dirty(Alive)` 这类特殊 miss 分支里作为临时权威数据源出现

## 写路径

`rw` 写请求的模型是：

1. `BackendRust` 传入任意 offset 和长度
2. `cache` 先做触达块计算，得出当前配置块大小下的逻辑块列表
3. 命中 resident 时，直接在 resident 块上打 patch
4. resident miss 且命中活着的 `spilled_dirty` 时，先从 temp 取完整块，再安装 resident 并应用 patch
5. 其他 miss 仍然先拿到完整块视图，再应用 patch
6. patch 完成后只修改 resident 数据和脏位
7. 只有后续 snapshot / spill / flush 时，这份 dirty 数据才会进入 temp
8. 远端发送由后续 flush 推进

这版固定不允许“构造一个不完整块再直接远端写”。

也就是说：

- partial write 仍然可以对外暴露
- 但缓存内部必须先得到完整块，再生成规范块状态

## 当前剩余问题

temp 相关的一致性与 miss 重入问题当前已经按 `temp v3` 收口。

当前尚未单独实现的是 `cold-chain` 旁路：

- 顺序 cold read / cold write miss 仍主要走 resident 主链
- 其中重点在写：
  - 非 temp 命中的 cold write miss 当前仍然会先 remote read 整块，再 patch
  - 顺序 full-block / 累积覆盖写还没有独立的绕行链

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
