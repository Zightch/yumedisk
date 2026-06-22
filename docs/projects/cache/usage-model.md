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
- 再进 orchestration 做 resident / pre_write / temp / remote 裁决
- `pre_write` 只承接 `resident miss + authoritative temp miss` 的冷写块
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
5. resident miss 且 temp miss，但命中 `pre_write` 时，先形成完整块视图并安装 resident
6. resident、可读 temp 和 `pre_write` 都没有时，才向 `DiskSession` 发 aligned read
7. 读到或物化出整块后，再把需要的字节区间返回给 `BackendRust`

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
5. resident miss 且 authoritative temp miss 时，先把局部写合并进 `pre_write`
6. 若 `pre_write` 已经补满整块，优先直接提升到 authoritative temp；不足整块则继续停留在 `pre_write`
7. 只有 `pre_write` 读物化、到龄 drain、容量回收或 temp hit 安装 resident 时，才需要形成完整块视图
8. patch 完成后，数据要么停留在 resident dirty，要么停留在 `pre_write`，要么已进入 authoritative temp
9. 远端发送由后续 flush 推进

这版固定不允许“构造一个不完整块再直接远端写”。

也就是说：

- partial write 仍然可以对外暴露
- 但缓存右侧仍然只处理规范整块
- 是否立刻形成完整块，当前由 resident / temp / `pre_write` 三层裁决

## `pre_write` 四链

当前 `pre_write` 不是一个单纯的“先记一笔局部写”的旁路表，而是冷写 miss 路径里的正式 staging 层。为了避免后续讨论把语义混在一起，这里把它拆成四条固定理解链。

### 数据链

当前 `pre_write` 的数据流固定如下：

1. `resident miss + authoritative temp miss` 的写，先落入 `pre_write`
2. `pre_write` 以逻辑块为单位持有整块 staging buffer，同时记录 covered ranges、`first_write_at` 和 reservation
3. 命中已有元素的后续写，会继续把 patch 合并进同一个 `pre_write` 元素
4. 当元素已经覆盖满整块时，若 temp 预算可用，会优先走 `pre_write -> temp`
5. 当元素仍是不完整块时，不会立刻 remote read；只有读物化、到龄 drain、容量回收或强制 flush 才会形成完整块视图
6. 当前读命中 `pre_write` 时，会先物化整块并安装 resident，再从 resident 返回本次读
7. 当前 worker drain `pre_write` 时，完整块直接写 temp；不完整块先 remote read 整块，再叠加 `pre_write` 覆盖，最后写 temp

也就是说，`pre_write` 自己持有的是“整块视图里的局部有效内容”，不是远端已经补齐的完整权威块。

### 控制链

当前 `pre_write` 的动作裁决固定如下：

1. 前台写 miss 先查 resident
2. resident miss 后再查活着的 `spilled_dirty`
3. authoritative temp miss 后，才进入 `pre_write`
4. 若命中已有 `pre_write` 元素且没有 reservation，直接合并 patch
5. 若命中已有 `pre_write` reservation，当前同块读写等待 reservation 完成
6. 若新写把元素补满整块，前台会先把它排入 `pre_write -> temp` job
7. 若 `pre_write` 已满且当前写需要新建元素，前台会先选择最老元素排入 drain job，再重试当前写
8. worker 侧只通过 orchestration 的 queue / reservation 接手 `pre_write` drain，不直接越层改 resident 或 temp catalog

这条控制链的重点是：

- `pre_write` 只在 `resident miss + authoritative temp miss` 时介入
- `pre_write -> resident` 和 `pre_write -> temp` 都必须经过 orchestration transition 提交

### 阻塞链

当前 `pre_write` 相关阻塞固定如下：

1. 同块 `pre_write` 一旦进入 reservation，后续同块读写都会等待，不允许并发重复物化或并发重复 drain
2. 命中已有 `pre_write` 元素的合并写，不因为 `pre_write_slots` 已满而阻塞
3. 只有“当前写需要新建 `pre_write` 元素”时，才会受 `pre_write_slots` 背压
4. `pre_write` 已满时，前台会先触发最老元素 drain job；若这个 drain 也拿不到 temp 预算，当前写才真正等待
5. 读命中 `pre_write` 时，若当前块正被 reservation 占用，则本次读等待状态变化；若可以物化，还要继续遵守 resident admission 规则
6. `pre_write` 满整块但暂时拿不到 temp 预算时，不构成新的全局阻塞；该块继续保留在 `pre_write`

所以 `pre_write` 的阻塞不是“全局冻结”，而是：

- 同块 reservation 串行
- 新建元素受容量背压
- drain 受 temp 预算背压

### 逻辑链

当前 `pre_write` 的逻辑角色固定如下：

- 它是冷写 miss 的第一承接层，不是 resident 的附属脏位，也不是 temp 的真假前置态
- 它的目标是把“第一笔 partial write 就 remote read 整块”的成本延后
- 它当前不只是写路径结构；读 miss 命中 `pre_write` 时，也会触发整块物化并安装 resident
- 它和 temp 的职责不同：
  - `pre_write` 负责局部覆盖合并与后续 handoff
  - temp 负责 authoritative staging / spill / flush

当前这版实现里，`pre_write` 已经实质参与：

- 冷写 miss 的第一落点
- 读 miss 的特殊物化分支
- worker 的整块形成与 temp 推进分支

所以后续如果要讨论重构，不能把 `pre_write` 继续理解成“只存几段 patch 的被动表”；它已经是缓存主链中的一个正式层。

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
