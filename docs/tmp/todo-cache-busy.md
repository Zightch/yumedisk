# tauri-client 网盘卡片缓存忙状态方案

## 0. 目标

给 `tauri-client` 的网盘卡片新增一个运行态标签：

- 放在现有 `未挂载 / 已挂载 / 无效` 状态标签左边
- 当当前 cache 仍有脏块，或者 temp 里仍有未完成任务时，展示 `缓存中`
- 当没有脏块且没有 temp 未完成任务时，不展示该标签
- 要求实时更新

本轮目标不是扩展新的 cache 语义，而是把“cache 当前是否仍在忙”这件事收成一个唯一真实来源，并贯通到卡片展示。

## 1. 当前现状

### 1.1 `cache` 当前没有正式生产观测口

当前 `cache` 已有测试用快照：

- `debug_snapshot()`
- `CacheSnapshot`

但它们只在：

- `#[cfg(any(test, feature = "test-hooks"))]`

下可用，不适合作为正式产品功能的运行态接口。

同时，测试快照暴露的是大量内部结构细节：

- resident blocks
- dirty ranges
- spilled dirty
- active temp blocks

这不符合当前需求的最小接口原则。

### 1.2 `tauri-client` 自己并不持有 mounted network media

`tauri-client` 的 `DiskRuntime` 在 mounted 后只保留运行态记录，不直接持有 live `NetworkMedia`。

挂载后的 `NetworkMedia` 已移交给 `BackendRust` 持有。

因此卡片如果想读 mounted 网盘的 cache 活动状态，不能从前端或 `runtime_store` 自己推导，必须从真正持有 cache 的地方读。

### 1.3 当前前端已有一条运行态刷新链

`src-tauri` 当前有一个后台 watcher 线程，每 `250ms` 做一轮运行态同步：

- `backend_runtime::sync_runtime_state(...)`
- `network_runtime::sync_runtime_state(...)`

如果发现运行态有变化，就发出：

- `network-runtime-changed`

前端 `useHomeBootstrap.ts` 已监听这个事件，并重新调用：

- `queryHomeDiskList()`

所以这条链已经是列表级实时刷新主路径。

## 2. 单一状态来源

这次“缓存中”状态的唯一判断点应当在 `cache` 自身。

上层不再自行理解：

- resident dirty
- spilled dirty
- active temp op
- temp 文件数量
- memory backend / file backend 差异

统一只读取 `cache` 对外暴露的最小结果。

## 3. 核心判断式

建议在 `cache` 中定义一个正式运行态快照：

```text
CacheActivitySnapshot {
  dirty_block_count: usize,
  active_temp_op_count: usize,
}
```

统一判断式：

```text
cache_busy = dirty_block_count > 0 || active_temp_op_count > 0
```

其中：

- `dirty_block_count` 包含：
  - resident 中仍有 `dirty_ranges` 的块
  - `spilled_dirty` 中仍存在的块
- `active_temp_op_count` 即当前 `active_temp_ops.len()`

上层不看更细节的内部结构。

## 4. 正式方案

### 4.1 先改 `cache`

给 `cache::Cache` 增加正式生产接口，例如：

- `activity_snapshot() -> CacheActivitySnapshot`
- 或直接加 `is_busy() -> bool`

但建议保留快照结构，而不是只暴露 bool。因为：

- 当前卡片只需要 bool
- 但 `dirty_block_count / active_temp_op_count` 本身已经是足够稳定且最小的运行态语义
- 后续排障或轻量日志也更有用

这一步不复用测试版 `CacheSnapshot`，而是新增正式生产类型。

### 4.2 再改 `BackendRust`

当前 `Media` trait 只有：

- `size_bytes`
- `read_locked`
- `write_locked`

要让 mounted 盘也能读到 live cache 状态，建议给 `Media` trait 增一个默认空实现的运行态查询口，例如：

```text
fn cache_activity(&self) -> Option<MediaCacheActivitySnapshot>
```

默认返回 `None`。

只有带 cache 的 `NetworkMedia` 覆写它，并把结果委托给内部 `cache.activity_snapshot()`。

这样：

- 内存盘 / 文件盘 / bypass network media 不需要伪造状态
- mounted network media 的 cache 状态仍然从真正持有 cache 的 media 读取

### 4.3 扩展 `ManagedDiskSnapshot`

在 `BackendRust` 的 managed disk snapshot 上增加运行态字段，例如：

- `cache_busy: bool`

这里建议把它放在 managed snapshot / home disk item 顶层，不塞进 `media.kind === "network"` 的配置对象里。

原因：

- `cacheEnabled` / `compressionEnabled` 是配置态
- `cacheBusy` 是运行态

两者不应继续混在同一层语义对象里。

### 4.4 透传到 `tauri-client`

`query_home_disk_list()` 当前已经是卡片数据唯一来源。

因此只需要把 `cache_busy` 一路映射到：

- `HomeDiskListItem.cacheBusy`

不需要再新增独立查询接口。

### 4.5 UI 只做展示

卡片层只读 `disk.cacheBusy`：

- `true` 时显示 `缓存中`
- `false` 时不显示

不在前端继续推导：

- dirty block
- temp task
- mounted/unmounted 特例

## 5. 实时更新方案

当前不建议新开第二套前端轮询，也不建议让 `cache` 自己直接感知 Tauri 事件。

建议复用现有 `250ms` 后台 watcher：

1. watcher 每轮继续做当前的 backend / network runtime 同步
2. 同时读取 managed disk 的 `cache_busy`
3. watcher 内部保留上一轮的 `target_id -> cache_busy`
4. 只要有任一盘的 `cache_busy` 发生变化，就复用现有：
   - `network-runtime-changed`
5. 前端收到事件后仍走已有的：
   - `queryHomeDiskList()`

这样可以保持：

- 单一刷新链
- 单一列表查询口
- 单一前端事件入口

## 6. 当前边界

按当前结构，这个标签主要会在 mounted network disk 上体现出实时意义。

原因是：

- mounted 时 live `NetworkMedia` 真实存在
- cache 真实存在并持续变化

而 `unmounted / invalid` 场景下通常没有 live media，也就没有 live cache 运行态。

因此：

- 标签位置始终保留在状态标签左边
- 但大多数 `unmounted / invalid` 网盘不会显示 `缓存中`

这是当前实现结构下的真实边界，不额外制造第二份镜像状态去模拟。

## 7. 落地步骤

建议按下面顺序推进：

1. 在 `cache` 中新增正式 `CacheActivitySnapshot` 与 `activity_snapshot()`
2. 给 `BackendRust::Media` 增默认运行态查询口
3. 让 `NetworkMedia` 暴露 live cache activity
4. 扩展 `ManagedDiskSnapshot`
5. 扩展 `tauri-client` 的 `HomeDiskListItem`
6. 在 `DiskCard.vue` 增加 `缓存中` 标签
7. 复用现有 `250ms` watcher，把 `cache_busy` 变化纳入 `network-runtime-changed` 发射条件

## 8. 测试要求

至少覆盖：

- `cache`
  - resident dirty 存在时 busy 为 true
  - spilled dirty 存在时 busy 为 true
  - active temp op 存在时 busy 为 true
  - quiescent 时 busy 为 false
- `BackendRust`
  - 默认 media 返回无 cache activity
  - `NetworkMedia` 能把 live busy 状态映射到 snapshot
- `tauri-client`
  - `query_home_disk_list` 正确透传 `cacheBusy`
  - `DiskCard` 在 `cacheBusy=true` 时显示 `缓存中`

## 9. 本轮原则口径

这次不做：

- 第二套前端轮询
- 前端自行拼 cache 内部状态
- `cache` 内部结构整包外露
- 为未挂载盘伪造一套“历史缓存忙状态”

这次只做：

- `cache` 正式运行态最小观测口
- mounted live media 的唯一状态来源
- 列表卡片最小展示闭环
