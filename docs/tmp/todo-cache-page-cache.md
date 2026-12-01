# Cache flush 统一改造 TODO

> 状态：计划（2026-12-01）。目标是用 `flush` 取代 `pre_write`，并补齐 TTL、
> 字节容量和跨请求合并；只列与当前代码的差距和需要改的地方。

## 1. 目标结构

最终只保留一个“未写远端的脏数据层”：

```text
BackendRust
  -> cache
     -> touched
     -> resident（固定 4 KiB 块）
     -> flush（唯一脏数据/范围合并/远端写出口）
     -> execution / worker
  -> DiskSession
```

`resident` 只负责 4 KiB 块缓存、2Q、dirty ranges；`flush` 负责所有尚未写远端的
实际字节范围、跨请求合并、TTL、容量、inflight 顺序和远端写。`pre_write` 删除。

## 2. flush 层 8 点要求

0. **块模型**：resident 的块固定按 4 KiB 偏移和长度对齐；flush 处理实际字节范围，
   不要求块对齐，也不填洞。
1. **resident 淘汰/刷新**：resident 淘汰或后台 snapshot 产生的 dirty ranges 进入
   flush pending，与已有 pending 合并。
2. **写 resident miss**：直接进入 flush pending，不经过 pre_write，不做整块 RMW。
3. **读 resident miss + flush 命中**：
   - flush 对“请求块”给出权威视图：
     - 完整覆盖：不访问远端；
     - 部分覆盖：只对缺口读远端，flush 覆盖部分不再读；
   - flush 返回该块的权威数据，**不决定是否安装 resident**；
   - 前台按 touched 区间裁剪后返回左侧；
   - resident/读策略负责是否安装、是否记录 hit、是否 admission；
     当前保持“不安装”。
4. **读 resident miss + flush miss**：直接按 4 KiB 块对齐读远端，并走 resident
   的读缓存策略。
5. **容量**：flush pending 按总字节数限制；达到上限后新的 submit 阻塞，同时
   立即派发最老的范围，直到容量释放。
6. **inflight 重叠**：与 inflight 重叠的 submit 阻塞当前提交者；不重叠的提交
   继续进入 pending 并合并。scheduler 不与 inflight 重叠的范围并发派发。
7. **ack 语义（简化）**：远端 ack 后立即删除该范围并释放容量，本地权威性立刻
   失效；不引入 reader/dropping/droped 生命周期。并发安全由“读在 state 锁内
   拷贝、ack 在同一把锁内删除”保证；ack 之后的新读 miss 走远端。
8. **合并语义**：
   - 相邻或重叠范围合并；有洞不填；
   - 内容后提交覆盖先提交；
   - TTL 取合并范围内最早的 `first_seen + ttl`，后写不延长；
   - `Immediate` 提交（large write、满块等）的 `due_at = now`。

## 3. 当前行为与差距

| 要求 | 当前实现 | 差距 |
| --- | --- | --- |
| 0 4 KiB resident 对齐 | 已满足 | 无 |
| 1 淘汰/刷新进 flush | 已满足 | 无 |
| 2 写 miss 直接进 flush | 先进入 `pre_write`；满块/TTL/容量才提交 flush | 需要改写路径并删除 pre_write |
| 3 flush 完整/部分命中 | `LoadFlushForForegroundRead` 已实现：完整不读远端、部分只读缺口；**读命中不安装 resident** | 已满足，保持现状 |
| 4 flush miss 远端 4 KiB 读 | 已满足（resident placeholder + 整块读） | 无 |
| 5 字节容量 + 满时阻塞/推最老 | **没有** pending 字节预算；pending 无上限 | 需要新增 |
| 6 inflight 重叠阻塞、pending 继续合并 | 已满足（前台等待；scheduler 跳过重叠） | 无 |
| 7 ack 立即失效 | **已经是**：`ack()` 立即删除 inflight 范围并释放数据；没有 reader 状态 | 已满足；补容量计数与测试 |
| 8 TTL/最早时间/后写覆盖 | 合并与后写覆盖已有；**没有 TTL / due_at**；pending 非空且 inflight 空就立刻派发 | 需要新增 |

补充说明（当前代码事实）：

- 读 `resident miss + flush 命中` 走 `LoadFlushForForegroundRead` → `read_flush_block`：
  - `overlay_block` 在 state 锁内把 pending/inflight 拷入块缓冲；
  - 缺口按绝对范围逐段 `AtIo.read_at`；
  - flush 返回的是**请求块的权威视图**，不是“只返回请求字节”；前台再用
    `touched.copy_from_block` 裁剪出本次请求区间；
  - flush 不安装 resident、不记录 hit、不触发 admission；是否安装由
    resident/读策略决定，当前保持“不安装”。
- 写 `resident miss + flush 命中` 目前走 `LoadFlushForInstall`（拼块后安装
  resident 再 patch）。按第 2 点改为直接 `flush.submit` 后，这条路径和
  `LoadFlushToResident`、pending patch 安装都可以删除。
- ack 当前是“直接删除”，所以第 7 点不需要 `Dropping/Droped`；需要补的是
  容量计数在 ack 时同步减少，并加并发测试证明读不会在 ack 后拿到已释放数据。

## 4. 工作内容（只列需要改的）

### 4.1 flush 数据结构与合并

- `FlushRange` 增加：
  - `first_seen: Instant`（或 `due_at: Instant`）；
  - `submit_seq: u64`（用于明确后写覆盖先写的顺序，避免依赖到达顺序）。
- `submit` 增加策略：
  - `Immediate`：`due_at = now`；
  - `Hold { ttl }`：`due_at = now + ttl`。
- 合并规则：
  - 相邻/重叠合并；
  - 覆盖字节用 `submit_seq` 大的覆盖小的；
  - `due_at` 取合并范围的最早值；
  - 有洞不合并。
- `pending_bytes` 统计；`ack`/失败 requeue/删除时同步更新。

### 4.2 容量与派发

- 新增 `flush_pending_limit_bytes`（默认例如 64 MiB）。
- `submit`：
  - 若 `pending_bytes + new > limit`：
    - 通知 scheduler 立即选择最老范围派发；
    - 当前 submit 阻塞在 `flush_capacity_changed`，直到容量降到 limit 以下；
    - 与 inflight 重叠的等待仍优先按第 6 点处理。
- scheduler 派发条件从“inflight 空且 pending 非空就整批取”改为：
  - `inflight == 0`；
  - 选择 `due_at <= now` 的范围；
  - 若 `pending_bytes >= limit`，额外选择 `due_at` 最早的范围直到释放足够容量；
  - 选中的范围若与未选中范围相邻，可一并合并发出（提前发送无害）；
  - 单批不超过 `flush_batch_max_bytes`（新增，默认例如 4 MiB），单个超大范围
    不拆分，交给传输层拆帧。
- `Immediate` 范围不等 TTL；`Hold` 范围在 TTL 到期前不发，除非容量触发或
  `flush_and_wait` 强制。
- `flush_and_wait`/stop：忽略 TTL，按现有强制 flush 语义推进。

### 4.3 写路径改为直接提交 flush

- `planning::prepare_write_miss`：
  - 删除 `pre_write.merge_or_create`、满块提升、容量回收 pre_write；
  - resident miss（非 LoadingRemote）直接返回 `SubmitFlush` 动作：
    - partial 写提交实际 patch 范围，`Hold { ttl }`；
    - 覆盖整块或 large write 旁路提交 `Immediate`（具体阈值见 4.5）。
- `foreground::write_touched_block`：
  - 处理 `SubmitFlush`：调用 `flush.submit`，必要时阻塞容量/重叠；
  - 不再有 `PreWritePatched` / `SubmitPreWrite` / `LoadFlushForInstall`。
- 删除 `LoadFlushToResident`、`enqueue_pending_patch` 在写路径的使用；
  `resident` 的 `pending_patches` 仅保留给远端整块读期间的写命中。
- 写调用返回语义不变：本地已接受，远端异步。

### 4.4 删除 pre_write

- 删除 `cache/src/pre_write/` 整个模块。
- `CacheRuntimeState` 删除 `pre_write` 字段。
- 删除：
  - `PreWriteReservation`、`PreWriteSnapshot`、`PreWriteCatalog`；
  - `ReserveReadMaterialize` / `ReserveFlushSubmit` 生命周期；
  - `MaterializePreWriteForForegroundRead` job 和 executor 实现；
  - `SubmitPreWrite` / `PreWritePatched` 动作；
  - `read` 路径的 `pre_write` 查询和物化分支；
  - `write` 路径的 pre_write merge、容量回收、TTL drain；
  - `pre_write_slots`、`pre_write_ttl` 配置、`cc pre=` / `cc ttl=`；
  - scheduler 的 pre_write 扫描和 `PreWriteFlushCause`。
- `touched`/resident 不感知 pre_write。

### 4.5 策略与配置

- 新增：
  - `flush_merge_ttl`（默认 3 s，对齐原 pre_write TTL）；
  - `flush_pending_limit_bytes`（默认 64 MiB）；
  - `flush_batch_max_bytes`（默认 4 MiB）；
  - `flush_immediate_bytes`（默认 64 KiB，覆盖 large write/满块 immediate）。
- `CacheConfig` / `NetworkCacheDefaults` / `cc`：
  - 删除 `pre_write_slots`、`pre_write_ttl`、`pre=`、`ttl=`；
  - 增加 `flush_ttl=`、`flushlimit=`、`flushbatch=`、`flushbig=`（命名可按现有 cc 风格调整）。
- 写策略：
  - 实际范围覆盖整块：`Immediate`；
  - large write 且不覆盖 resident：`Immediate`；
  - 其余 partial：`Hold { flush_merge_ttl }`。
- 读策略：
  - flush 对请求块返回权威视图：完整命中不读远端，部分命中只读缺口；
  - flush 不决定是否安装 resident；前台只把 touched 区间返回左侧；
  - resident/读策略当前保持“flush 命中不安装、不记录 hit”，以后是否增加
    admission 由读策略单独决定；
  - flush miss 4 KiB 对齐读并安装 resident（现有行为）。

### 4.6 诊断与测试

- 诊断快照增加：
  - `flush_pending_bytes`（已有字段保留）、`flush_pending_limit_bytes`、
    `flush_oldest_pending_age_micros`、`flush_due_range_count`。
- 测试：
  - TTL：连续两次相邻 4K 写，3 s 合并成一笔；后写不延长 due；
  - 容量：pending 达到 limit，submit 阻塞，scheduler 推最老范围后唤醒；
  - immediate：large write / 满块不等 TTL；
  - 重叠：与 inflight 重叠的 submit 阻塞，不重叠的继续合并；
  - 读：flush 完整命中不读远端、不安装 resident；部分命中只读缺口；
  - ack：ack 后立即失效，后续读 miss 走远端；读在 ack 前开始仍返回正确数据；
  - 有洞：两个不相邻范围保持两笔写；
  - 删除 pre_write 后：512 B 冷写只写 512 B，不读整块；
  - 端到端：NTFS 识别、图片预览、顺序写吞吐回归。
- 文档：
  - cache README/组件/状态/编排/worker/运行约束/性能指标/SDK；
  - rust-cli `cc` 帮助和 network.md；
  - 删除 `pre_write.md`，flush.md 补充 TTL/容量/ack 语义。

## 5. 明确不改的部分

- resident 2Q、dirty ranges、pending patches、load/evict 逻辑不重写。
- large read 旁路、readahead 不动。
- flush 仍是唯一远端写出口；send worker 并发和 `HeavyIoGate` 不动。
- 读 flush 命中不安装 resident，本轮不把 admission 引入 flush。
- ack 不加 reader/dropping/droped 状态；并发安全依赖 state 锁内拷贝 + 锁内删除。

## 6. 验收口径

1. 写 resident miss 不再产生 pre_write；512 B 冷写在 TTL 后只有一笔 512 B WriteAt。
2. 同一 TTL 窗口内的相邻 4K 写合并成更大范围；有洞仍是多笔。
3. pending 字节达到上限时 submit 阻塞，scheduler 先发最老范围。
4. 读 flush 完整命中不访问远端；部分命中只读缺口。
5. ack 后本地权威性立刻失效，新读 miss 走远端；进行中的读返回正确数据。
6. 识别/预览/顺序写三组回归不退化，压缩率按范围分桶不下降。
