# Cache flush 统一改造 TODO

> 状态：已完成（2026-12-01）。`flush` 已取代 `pre_write`，补齐 TTL、字节容量和
> 跨请求合并。实施记录见第 11 节。
>
> 后续读路径改造（多块读整段下发）见
> [todo-cache-read-span.md](../2026-12-01-cache-read-span/todo-cache-read-span.md)。

## 1. 定位与本质

现在的 `flush` 本质上是旧 `temp` + `pre_write` 的合并优化版：

- 旧 `temp` 提供：实际范围存储、范围排队、远端写出口、ack/失败重试；
- 旧 `pre_write` 提供：冷写暂存、3 s TTL、同块局部写合并；
- 新 `flush` 把两者收成一个脏数据层：所有尚未写远端的字节、所有跨请求合并、
  TTL、容量、inflight 顺序和远端写都只在这里。

它保证两件事：

1. **读写一致性**：读优先 resident、再 flush pending/inflight、最后远端；
   flush 是远端写唯一出口，重叠提交不能同时在飞；ack 前本地数据权威，ack 后
   立即失效并走远端。
2. **权威来源唯一**：一个字节在任一时刻只属于 resident dirty、flush pending、
   flush inflight 或远端之一；不存在第二份 staging buffer、第二套写队列或
   第二套合并逻辑。

`pre_write` 删除后，这个“唯一脏数据层”才真正成立。

## 2. 目标要求

### 2.1 目标结构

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
实际字节范围、跨请求合并、TTL、容量、inflight 顺序和远端写。

### 2.2 flush 层 8 点要求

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

### 2.3 前置条件

- 传输层 4 字节帧和 64 KiB 业务上限已完成；
- compact 64 KiB 上限和静态表已完成；
- cache 已完成 4 KiB 块、32 KiB readahead、large read/write 旁路；
- `temp` 已替换为 range `flush`（pending/inflight、ack、requeue、重叠阻塞）。

### 2.4 轮次范围

本轮只做 `flush` 与 `pre_write` 的统一：TTL、字节容量、派发策略、写路径直提
flush、删除 pre_write、配置/诊断/测试/文档。不修改块大小、readahead、large I/O
旁路、compact 或 UI。

## 3. 当前现状与差距

### 3.1 差距表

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

### 3.2 当前代码事实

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
- pending 目前无 TTL、无字节预算；scheduler 看到 `inflight == 0 && pending > 0`
  就整批取走，跨请求合并完全取决于提交是否赶上同一个调度窗口。

### 3.3 本轮需要补齐的缺项

1. `FlushRange` 的 `first_seen`/`due_at` 和 `submit_seq`；
2. pending 字节计数、容量上限、满时阻塞和最老范围派发；
3. 写 miss 直接提交 flush，删除 pre_write 路径；
4. pre_write 模块、状态、动作、job、配置、测试和文档全部删除；
5. 派发从“整批 pending”改为“到期/容量触发的最老范围 + 相邻合并”；
6. 诊断补充 pending 字节、上限、最老年龄、到期范围数。

## 4. 工作内容

1. **flush 数据结构**：`first_seen`/`due_at`、`submit_seq`、`pending_bytes`、
   `submit(Immediate | Hold { ttl })`、按最早 due/后写覆盖合并。
2. **容量与派发**：`flush_pending_limit_bytes`、满时阻塞 submit、scheduler 选择
   到期/最老范围、`flush_batch_max_bytes`、`flush_and_wait` 忽略 TTL。
3. **写路径**：`prepare_write_miss` 返回 `SubmitFlush`；删除 pre_write merge、
   满块提升、容量回收；删除 `LoadFlushForInstall` 和 `LoadFlushToResident`。
4. **删除 pre_write**：模块、state 字段、动作、job、配置、scheduler 扫描、
   read 物化分支、测试。
5. **配置/诊断**：新增 flush 参数；`cc` 删除 `pre=`/`ttl=`；诊断增加容量和
   年龄字段。
6. **测试/文档**：见第 6、7 节。

## 5. 实现细节

### 5.1 flush 数据结构与合并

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

### 5.2 容量与派发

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

### 5.3 写路径改为直接提交 flush

- `planning::prepare_write_miss`：
  - 删除 `pre_write.merge_or_create`、满块提升、容量回收 pre_write；
  - resident miss（非 LoadingRemote）直接返回 `SubmitFlush` 动作：
    - partial 写提交实际 patch 范围，`Hold { ttl }`；
    - 覆盖整块或 large write 旁路提交 `Immediate`（具体阈值见 5.5）。
- `foreground::write_touched_block`：
  - 处理 `SubmitFlush`：调用 `flush.submit`，必要时阻塞容量/重叠；
  - 不再有 `PreWritePatched` / `SubmitPreWrite` / `LoadFlushForInstall`。
- 删除 `LoadFlushToResident`、`enqueue_pending_patch` 在写路径的使用；
  `resident` 的 `pending_patches` 仅保留给远端整块读期间的写命中。
- 写调用返回语义不变：本地已接受，远端异步。

### 5.4 删除 pre_write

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

### 5.5 策略与配置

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

### 5.6 诊断

- `CacheDiagnosticSnapshot` 增加：
  - `flush_pending_limit_bytes`；
  - `flush_oldest_pending_age_micros`；
  - `flush_due_range_count`。
- 保留已有 `flush_pending_range_count/pending_bytes/inflight_range_count/inflight_bytes`。
- 诊断只读、`try_lock`，不等待 condvar、不改变调度。

## 6. 测试工作

### 6.1 flush 单元测试

- TTL：连续两次相邻 4K 写，在 3 s 窗口内合并成一笔；后写不延长 `due_at`；
- 重叠：后提交覆盖先提交，`submit_seq` 顺序正确；
- 有洞：两个不相邻范围保持两笔写；
- immediate：`Immediate` 不等待 TTL；
- 容量：pending 达到 limit，submit 阻塞，scheduler 推最老范围后唤醒；
- ack：ack 后范围立即删除、字节释放；失败 requeue 计数正确；
- inflight 重叠：submit 阻塞，不重叠的 submit 继续合并。

### 6.2 cache 集成测试

- 写 resident miss 不再产生 pre_write；512 B 冷写在 TTL 后只有一笔 512 B `WriteAt`；
- resident dirty victim 淘汰：一次多块写在一个 burst/窗口内合并成连续范围；
- 读 flush 完整命中：不读远端、不安装 resident；部分命中只读缺口；
- flush miss：4 KiB 对齐读并安装 resident；
- ack 后新读 miss 走远端；ack 前开始的读仍返回正确数据；
- 大读/大写旁路、readahead 行为不回归。

### 6.3 端到端与回归

- 512 B 冷写：`.ydcap` 一笔写，pcap 只有对应长度 `WriteAt`；
- NTFS 识别：至少 C2/C4 在 L0 和 L3 各 3 轮，`T_recognition` 不退化；
- 图片预览：15 张图片，cache 与 direct 差异保持 ≤ 数个百分点；
- 顺序写：512 MiB 顺序写吞吐和写范围分布，确认 TTL/容量没有引入阻塞；
- 压缩率：按范围分桶，4K/8K/16K 的 `body/logical` 不下降。

### 6.4 回归命令

```bash
cd cache && cargo test
cd windows/host-media && cargo test
cd windows/rust-cli && cargo test
cd server && go test ./...
```

## 7. 文档工作

- cache：`README.md`、`components.md`、`state.md`、`orchestration.md`、
  `worker.md`、`runtime-constraints.md`、`perf.md`、`flush.md`；
- 删除 `pre_write.md`，所有 `pre_write` / `temp` 旧描述改为 flush；
- `cache/cache-SDK文档.md`：公开接口、配置、诊断字段、错误；
- `windows/rust-cli`：`cc` 帮助、`network.md` 默认值和参数；
- 进度文档：记录实现和回归结果。

## 8. 开发原则

1. **极简核心原则**：只保留一个脏数据层 `flush`，不新增第二套队列、burst
   窗口、reader 生命周期或 dropping 状态；本轮只做 TTL、字节容量、派发策略、
   写路径直提和删除 pre_write，UI 不涉及。
2. **激进更新原则**：直接删除 `pre_write` 的模块、状态、动作、job、配置和测试；
   不保留兼容开关、旧 TTL 路径或“以后可能用到”的 pre_write 分支。
3. **单一来源原则**：所有未写远端的字节只存在 `flush`；TTL、容量、范围合并、
   inflight 顺序和远端写只由 flush 持有；resident 只持有 4 KiB 块状态；
   不出现第二份 staging buffer 或第二个写出口。
4. **边界检查原则**：块对齐在 `TouchedLayout` 入口校验；flush 在 `submit` 校验
   范围长度、字节容量和策略；`AtIo` 只接受合法范围；worker 不重复判断块大小
   或 pre_write 状态。
5. **结构重构与层次依赖原则**：flush 只负责范围排队、合并、TTL、容量、ack 和
   远端写；不感知 resident 2Q、块安装、admission、readahead；依赖方向固定为
   cache → flush → AtIo，不反向引用。
6. **删除优先原则**：删除 `pre_write` 目录、`PreWrite*` 类型、pre_write 动作和
   job、pre_write 扫描、`pre_write_slots/pre_write_ttl`、`cc pre=/ttl=`、旧测试
   和文档；不保留旧语义的别名。
7. **测试覆盖原则**：覆盖 TTL 合并/不延长、后写覆盖、有洞不合并、容量阻塞、
   最老派发、immediate、inflight 重叠、完整/部分读、ack 后失效、512 B 冷写、
   resident 淘汰、端到端识别/预览/顺序写和压缩率分桶。
8. **文档跟随实现原则**：同步 cache 全部相关文档、SDK、rust-cli `cc` 和
   network.md；删除 `pre_write.md`；所有旧 `temp`/`pre_write` 描述改为 flush，
   并写清“谁校验、谁持有、谁发送、ack 后谁失效”。
9. **语言风格原则**：统一使用 `block`、`range`、`pending`、`inflight`、
   `due_at`、`first_seen`、`submit_seq`、`ack`、`权威视图` 等术语；写清
   resident、flush、前台、worker 各自负责哪一步，不用比喻或泛化描述。

轮次级约束：本轮只做 flush/pre_write 统一；块大小、readahead、large I/O 旁路、
compact 和 UI 均不在本轮范围。

## 9. 明确不改的部分

- resident 2Q、dirty ranges、pending patches、load/evict 逻辑不重写。
- large read 旁路、readahead 不动。
- flush 仍是唯一远端写出口；send worker 并发和 `HeavyIoGate` 不动。
- 读 flush 命中不安装 resident，本轮不把 admission 引入 flush。
- ack 不加 reader/dropping/droped 状态；并发安全依赖 state 锁内拷贝 + 锁内删除。

## 10. 验收口径

1. 写 resident miss 不再产生 pre_write；512 B 冷写在 TTL 后只有一笔 512 B WriteAt。
2. 同一 TTL 窗口内的相邻 4K 写合并成更大范围；有洞仍是多笔。
3. pending 字节达到上限时 submit 阻塞，scheduler 先发最老范围。
4. 读 flush 完整命中不访问远端；部分命中只读缺口。
5. ack 后本地权威性立刻失效，新读 miss 走远端；进行中的读返回正确数据。
6. 识别/预览/顺序写三组回归不退化，压缩率按范围分桶不下降。

## 11. 实施记录（2026-12-01）

### 11.1 已落地

| 项 | 结果 |
| --- | --- |
| `FlushRange` | 增加 `due_at`、`first_seen`、`submit_seq` |
| `FlushPolicy` | `Immediate` / `Hold { ttl }` |
| 合并语义 | 相邻/重叠合并；按 `submit_seq` 升序覆盖；`due_at`、`first_seen` 取最早 |
| 字节容量 | `pending_bytes` 增量维护；`flush_pending_limit_bytes` 超限阻塞并唤醒 scheduler |
| 派发 | `take_batch` 最老优先；`flush_batch_max_bytes` 软上限；`force` 忽略 TTL |
| 写路径 | resident miss 直接 `SubmitFlush`；删除 `LoadFlushForInstall` / `LoadFlushToResident` |
| pre_write | 模块、状态、动作、job、配置、测试、文档全部删除 |
| 诊断 | 新增 `flush_pending_limit_bytes`、`flush_due_range_count`、`flush_oldest_pending_age_micros` |
| 配置 | 新增 `flush_merge_ttl`、`flush_pending_limit_bytes`、`flush_batch_max_bytes` |
| cli | `cc` 删 `pre=`，`ttl=` 改为合并窗口，新增 `flushlimit=` / `flushbatch=` |

### 11.2 与计划不同的地方

1. **没有新增 `flush_immediate_bytes`**。`Immediate` 的判定完全可以由“写覆盖整块 +
   已有 `large_write_bypass_bytes`”表达；再加一个只在这两条路径上生效的阈值属于
   重复配置，违反“单一来源”和“极简核心”。需要调大同一条写走 immediate 的门槛时
   调整 `bigwrite=` 即可。
2. **读 flush 缺口的远端读合并成一次**。`overlay_block` 返回的缺口可能有多段
   （例如 flush 只覆盖块中间一段）。逐段读会放大往返次数，因此做法是：读
   `[first_gap, last_gap)` 到临时缓冲，再按缺口回填块。往返从 N 次降到 1 次，
   多读的字节不超过一个块。
3. **`resident.pending_patches` 保留但只在测试中使用**。生产写路径对
   `LoadingRemote` 块仍然返回等待，而不是排队 patch：远端读失败时占位块会被撤销，
   排队的 patch 会丢，等待则可以在失败后重试。`enqueue_pending_patch` 加了
   `#[cfg(test)]`，`mark_dirty_ranges` 随 pre_write 物化一起删除。
4. **顺带修复：远端整块读失败不再泄漏占位块**。原先 `read_remote_window` 出错时
   `?` 直接返回，`LoadingRemote` 占位块会永久留在 resident，后续读一直等待。
   现在失败路径调用 `finish_remote_load_failure` 撤销占位块，并新增
   `failed_remote_read_releases_the_placeholder` 覆盖。

### 11.3 测试

`cd cache && cargo test`：90 passed。新增/改写的用例覆盖：

- flush 单元：TTL 不延长、`force` 忽略 TTL、容量压力先发最老、单批字节上限、
  ack 后失效、requeue 保留 `due_at`；
- cache 集成：相邻 4K 写合并、有洞仍多笔、整块写不等合并窗口、容量阻塞、
  写 miss 直接进 flush、读 flush 命中不安装 resident、读失败释放占位块；
- 回归：`randomized_reads_and_writes_match_reference_model`、
  `quiesce_after_many_partial_writes_keeps_exact_ranges`。

### 11.4 端到端回归

已完成，结果见
[`cache-flush-unification-regression-2026-12-01.md`](../../../validation/cache-flush-unification-regression-2026-12-01.md)：

- 识别矩阵 L0/L3 各 4 组 3 轮，`T_recognition` 无系统性退化；
- 读写盘 cache 的写字节下降 36%–43%，写请求数减半（写放大消除）；
- C1 的读字节与改造前逐字节相同，读路径无放大；
- 预览 cache 2.74 s（前 2.87 s）、顺序写 191 MiB/s（直通 125 MiB/s）、
  压缩率按桶不下降；
- 512 B 冷写：文件系统层会被 BackendRust staging 合并成 128 KiB commit；用管理员
  直写卷对象（lock + dismount）绕过后，服务端只有一笔 512 B `WriteAt`；
- L3 交替 A/B + CPU 统计：绑核对识别时间无影响（客户端平均 22% / 峰值 60%，服务端
  空闲、steal 0）；压缩开时 cache 与直通持平，压缩关的读写盘 cache 慢约 33%，
  body 字节相同、读并发峰值两边都是 2，原因未定位。

