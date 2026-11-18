# “缓存中”标志语义简化与卡住排查 TODO

本轮把“缓存中”收敛为“还有没写到远端的数据”，并补一套常驻探针，用它定位“标志长期亮着、
但没有读写/网络活动”的真实原因，再按证据修复。

执行同时遵循：

- [`docs/development/development-principles.md`](../development/development-principles.md)
- [`docs/development/workflow.md`](../development/workflow.md)
- [`docs/development/runtime-structure.md`](../development/runtime-structure.md)
- [`docs/progress/README.md`](../progress/README.md)

## 1. 目标要求

1. “缓存中”只表示：还有没写到远端的数据。
   `busy = pending_write_fragments > 0 || resident 脏块 > 0 || temp_live > 0 || pre_write > 0`，
   即 `has_unflushed_writes`。
2. 去掉 2 秒保持窗口和 `active_temp_op_count`；cache/客户端不再按“最近写过”或
   “有 temp 操作在飞”判定忙。
3. 闪烁只在 UI 处理：前端可以 debounce 或设最短显示时间，后端只给当前现状。
   系统时间前后跳变不影响 busy。
4. 常驻轻量探针能在不预先开启 YDDR 的情况下保留最近 5–10 分钟的状态轨迹，
   并在“忙但没进展”时自动转储。
5. 探针能区分三类卡住：没有 worker 干活、缓存数据刷不出去、数据面请求没有响应。
6. 根据探针抓到的现场修复对应路径，修完后同类卡住能在自动转储里直接看出来。

验收：

| 项 | 判据 |
| --- | --- |
| 状态一致 | 每次 100 ms 采样，badge 与 `has_unflushed_writes` 完全一致；最后一笔 flush 完成后下一拍恢复不忙 |
| 时间无关 | 系统时间前后跳变一次，badge 不因此常亮或提前熄灭 |
| 探针开销 | 常驻采样不改变 4K QD1/QD32 IOPS 与 p99（相对本轮前基线在测量噪声内） |
| 轨迹完整 | 复现卡住后能从环形缓冲看到计数变化过程和最后一次进展；能判断卡在哪个计数 |
| 自动转储 | 忙超过设定阈值且无网络/队列进展时自动落盘，带 `stuck` 标记，不依赖手动 `diag stop` |
| 修复验证 | 实际卡住路径修复后，同一复现步骤不再出现长期忙；回归覆盖该路径 |

不做：协议改动、YDDR 结构重做、把 UI 去抖放回后端、为未知场景预留开关。

## 2. 当前现状

**判定链**

```
DiskCard.vue “缓存中”
  ← HomeDiskListItemSnapshot.cache_busy
  ← is_write_busy(ManagedDiskSnapshot)                  （tauri-client/backend/disk_service/activity.rs）
      = cache_busy
        || pending_write_fragments > 0
        || (last_write_activity_ms 距今 < 2 s)
cache_busy
  ← NetworkMedia::cache_busy
  ← CacheActivitySnapshot::is_busy                     （cache/src/activity.rs）
      = dirty_block_count > 0 || active_temp_op_count > 0 || pre_write_count > 0
dirty_block_count = resident 脏块 + temp_live + pre_write（cache/src/cache/state/mod.rs:43）
```

**当前能造成长期忙、但需要靠现场判断的状态**

- A：`pending_write_fragments` 卡住。`run_commit_loop` 调
  `commit_disk_runtime_staging`，返回 false 时只写日志，不重试也不丢弃记录；
  `media.instance.take()` 得到 `None` 或等租约超时会直接失败，记录和 pending 留在原地
  （`windows/BackendRust/src/runtime/staging.rs`、`runtime/dispatch.rs`）。
- B：cache 侧计数卡住。temp flush 一直失败时 temp 仍是 `Alive` 并反复重试；
  pre-write 到期但 temp 槽位不足（默认 384）；resident 脏块等待 snapshot/远端 load；
  worker 死亡或卡在 `execute_right_write/read` 时计数不动。
  （`cache/src/cache/orchestration/worker.rs`、`state/temp_catalog.rs`）
- C：数据面请求没有响应。`GatewayResponseFuture::recv()` 无超时，心跳是独立请求；
  服务端在 `admittedBeforeClose && sessionClosed` 时会丢弃已准入请求的响应
  （`windows/network-core/src/gateway_connection.rs`、
  `server/internal/sessionio/runtime.go`）。持有该请求的 flush/commit 会一直等。
- D：2 秒保持窗口 + 墙钟回拨。`last_write_activity_ms` 是 `SystemTime` 毫秒，
  `saturating_sub` 后时间回拨会让 badge 长亮到墙钟追上 `last + 2s`。

**探针现状**

- YDDR 只在诊断会话期间按需抓快照，复现时间长时容易只抓到尾部；
  `pending_write_fragments` 和 `last_write_activity_ms` 没有进任何诊断快照。
- cache 的 `CacheDiagnosticSnapshot` 已有 dirty/active/pre-write/temp 计数、
  队列深度与最老年龄、heavy-IO 在飞数；网络快照已有 pending 数与最老年龄，
  但没有常驻采样和自动转储。
- 现场还没有抓到过完整的一次卡住过程，A/B/C 哪一条是主因未确定。

## 3. 工作内容

按执行顺序排列，首项为当前优先动作。

1. **简化 busy 判定**
   - cache：`CacheActivitySnapshot::is_busy` 改为 `dirty_block_count > 0`；
     `active_temp_op_count` 不再参与判定，只保留为诊断字段；
     `dirty_block_count` 的分项（resident / temp_live / pre_write）单独暴露。
   - 客户端：`is_write_busy` 直接等于 `has_unflushed_writes`；删除 2 秒保持窗口；
     `last_write_activity_ms` 只留作诊断，并改成单调时钟（或删除，若探针已有时间戳）。
   - 删除测试和文档里“保持 2 秒”的旧口径。
2. **补缺失计数与 worker 心跳**
   - 缓存/后端：`pending_write_fragments` 最老记录年龄、commit 失败/重试次数、
     temp flush 失败次数、最后一次成功 flush 时间。
   - scheduler / executor / send worker 各加只增计数和最后进展时间，进入
     `CacheDiagnosticSnapshot`。
   - 这些字段同时进入 YDDR 快照和常驻探针。
3. **常驻环形缓冲**
   - 复用现有 100 ms runtime watcher 采样；`try_snapshot` 拿不到锁记 `skipped`。
   - 字段：target、单调时间戳、staging pending、resident/temp/pre-write/合计、
     active temp op、flush in-flight、exec/send 队列深度与最老年龄、网络 pending 数与
     最老年龄/op/offset/length、会话状态、last_read/last_write_progress、worker 心跳。
   - 脏块计数每次变化额外记一条转移记录。
   - 默认保留 5–10 分钟；覆盖时保留最近一段。
4. **自动转储与导出**
   - busy 连续超过阈值（默认 30 s）且没有网络进展（pending 年龄增长或收发字节不变）时，
     把环形缓冲 + 完整快照写盘并打 `stuck` 标记。
   - `diag stop` 或单独命令导出 JSONL/CSV；和 YDDR 会话放同一目录。
5. **UI 呈现**
   - 卡片 tooltip 显示原始计数（staging pending、dirty 分项、网络 pending 年龄）；
   - 需要时在 UI 做 debounce / 最短显示时间，不改后端状态。
6. **复现与定位**
   - 用常驻探针复现现场；按转储判断 A/B/C（或组合）；
   - 如果出现 A：确认失败位置和触发条件；如果是 B：确认卡在哪个计数、哪个 worker；
     如果是 C：确认 pending 请求的 op/offset/length 和会话状态。
7. **按定位结果修复**
   - A：提交失败重试与上限，超过上限走 `WriteFinalRejected` 并上报；
     `media.instance` 为空时退回队列/延后，不直接失败。
   - B：temp flush 失败加重试退避与上限；失败后把块标记为不可写并上报；
     必要时限制并暴露 temp 预算等待。
   - C：数据面请求加超时或 pending 年龄看门狗，超时走断线/重试路径；
     修正服务端“关闭后丢响应”与客户端 pending 清理的配合。
   - 三条都只修探针证实的路径，不顺手扩大范围。

## 4. 实现细节

- **busy 谓词**：只保留一个定义点。客户端 `has_unflushed_writes` 作为唯一入口，
  `is_write_busy` 不再叠加时间条件；cache 的 `dirty_block_count` 已经包含
  resident + temp_live + pre_write，不需要再加 `active_temp_op`。
- **时间戳**：`last_write_activity_ms` 改用单调时钟（`Instant` 起点 + 毫秒），
  只用于诊断；busy 判定不读墙钟。删除 `WRITE_ACTIVITY_HOLD_MS` 及对应测试。
- **环形缓冲**：放在 tauri 的 runtime watcher（已有 100 ms 周期），采样时对 cache、
  网络、后端快照都用 `try_*` 接口；拿不到就记一条 `skipped` 并继续。
  缓冲结构固定容量、覆盖最旧记录，不做动态扩容。
- **转移记录**：只有脏块合计、staging pending、网络 pending 数变化时追加一条，
  带前后值和单调时间戳；避免高频写入把环形缓冲冲掉。
- **自动转储条件**：busy 为真且（网络 pending 最老年龄增长 或 收发字节不变）
  持续超过阈值；阈值用常量，不新增配置项。转储包含环形缓冲、完整快照、
  当前 badge 计算输入。
- **心跳**：worker 循环每轮对计数器加一；诊断快照带计数值和最后进展时间，
  不额外起线程。
- **导出格式**：JSONL 一行一条，字段名与诊断快照一致；CSV 只在需要表格查看时导出。
  文件写在与 YDDR 会话相同的诊断目录，文件名带时间戳和 `stuck` 标记。
- **UI**：tooltip 只展示原始计数，不加解释文字；去抖参数放在前端组件内，
  不进入后端 DTO。

## 5. 测试工作

- 单元测试：
  - `is_busy` 只由 dirty 计数决定；`active_temp_op` 单独为真时不忙；
  - 删除保持窗口后，最后一次写时间不影响 busy；单调时钟下时间跳变不影响；
  - 环形缓冲覆盖、`skipped` 记录、转移记录的前后值；
  - 自动转储触发条件（busy 持续 + 无进展）与不触发条件（有进展）；
  - worker 心跳每轮递增，停滞后诊断能看出差距。
- 集成测试（cache 已有 test-hooks）：
  - 写 → flush 完成 → 下一次采样 busy 为假；
  - 构造 commit 失败：探针能看到 pending 不降，修复后按重试/上限行为收口；
  - 构造 temp flush 失败：探针记录失败次数与重试，退避生效；
  - 构造数据面响应丢失：pending 年龄增长，看门狗触发后走重试/失败路径；
  - 构造 worker 停住：队列深度增长但心跳不涨，自动转储带 `stuck`。
- 手工验证：
  - 用慢链路/大文件读写复现原现场，确认转储能还原完整过程；
  - 测量常驻探针前后的 4K IOPS、p99 和内存占用；
  - 时间跳变测试（手工改系统时间前后各复现一次）。

## 6. 开发原则

本轮逐条遵循 [`docs/development/development-principles.md`](../development/development-principles.md)，
每条只写落到本轮的具体约束：

- **1. 极简核心**：busy 只保留一个谓词，不新增配置项和抽象层；探针只采本轮排障需要的
  字段，不提前做通用 telemetry 平台；UI 只加原始计数，不加解释文字。
- **2. 激进更新**：直接替换现有 `is_write_busy` 和保持窗口，不保留旧判定开关；
  旧的 2 秒口径与测试一并删除，不做兼容分支。
- **3. 单一来源**：脏数据状态只由 cache 持有，客户端只读；badge 只从
  `has_unflushed_writes` 派生；`last_write_activity_ms` 不再参与状态判断。
- **4. 边界检查**：busy 谓词只在 cache 活动快照和客户端 activity 两处各有一个入口，
  不散落到 UI 或后端各处；探针输入（快照字段）在采样点校验一次。
- **5. 结构重构与层次依赖**：cache 计数留在 `cache` crate，客户端映射留在
  `disk_service/activity.rs`，采样留在 tauri runtime watcher；不把哨兵逻辑塞进
  cache 的状态机，也不在 UI 里复制状态。
- **6. 删除优先**：删除保持窗口、`active_temp_op` 判定和不再使用的字段/测试；
  探针字段如果两周内没有用于定位，就删掉，不长期保留。
- **7. 测试覆盖**：覆盖时间跳变、计数归零边界、环形覆盖、自动转储触发/不触发、
  commit 失败、flush 失败、响应丢失、worker 停滞；旧测试同步更新。
- **8. 文档跟随实现**：cache SDK 文档、诊断字段说明、`activity.rs` 注释随实现同步；
  完成项写入 `docs/progress/`，本待办不保留已完成内容。
- **9. 语言风格**：沿用 `staging`、`pre-write`、`temp`、`dirty`、`pending` 等现有术语；
  文档按 `docs/rules/documentation-rules.md` 检查，不写抽象形容词和复述句。

本轮附加约束（不属于仓库开发原则）：不改协议、不做 YDDR 结构重做、不把 UI 去抖放回后端；
探针常驻但必须低开销；修复范围只覆盖探针证实的卡住路径。
