# Cache 读路径按块对齐整段下发 TODO

> 状态：计划（2026-12-01）。目标是把「多块读被拆成每块一次远端往返」改成
> 「块对齐的整段一次交给网络层」，装 resident 仍在数据回来后按 4 KiB 做。
> 只列与当前代码的差距和需要改的地方。

## 1. 问题

L3（双向 2 Mbps、压缩关、读写盘）上 cache 比直通慢，10 轮实测：

| | 中位 | 范围 |
| --- | ---: | ---: |
| C2 cache，压缩关 | 2760 ms | 2712–4204 ms |
| C4 直通，压缩关 | 2535 ms | 2506–2661 ms |

`auth→volume` 段稳定慢 **+225 ms（+9%）**。识别窗口 `disk→volume` 的 33% 差距是
噪声（那个窗口横跨一次 544 ms 的 `$MFT` 大读，结束点取决定于 NTFS 放行时刻）。

根因在线上请求数：同一段 NTFS 元数据，直通发 `31232` 一整笔，cache 拆成 8 笔
`4096`；一次挂载的识别窗口里 cache 是 16 笔 4 KiB、直通是 2 笔 31 KB。
按 11–17 ms 的 RTT 算，14 次多余往返 ≈ 200 ms，和 +225 ms 对得上。

## 2. 现状（代码事实）

### 2.1 读入口

`Cache::read_locked`（`cache/src/cache/mod.rs`）：

1. `should_bypass_read` 命中 → `execute_right_read(offset, buffer)` 整笔直发；
2. 否则 `touched_blocks()` 逐块 `read_touched_block()`，**一块一个 job、一块一次
   远端读**。

### 2.2 逐块裁决

`plan_read_touched_block`（`orchestration/planning.rs`）：

| 块状态 | 动作 | 远端读 |
| --- | --- | --- |
| resident `Ready` | `Copied` | 0 |
| resident `LoadingRemote` | `Wait` | – |
| flush 覆盖 | `LoadFlush` | `read_flush_block`：锁内 overlay，缺口按首尾跨度读一次，不装 resident |
| 都没有 | `LoadRemote { block_index, read_len }` | 一块一次 |

### 2.3 `read_len` 只有两个来源

`readahead_len` 的四条门槛：`length <= block_size`、`touched.len() == 1`、
`offset == block_base`、`last_read_end == offset`。合起来实际只有「4 KiB 整块 +
块对齐 + 首尾相接」的顺序读能拿到 32/64 KiB 窗口；**任何跨块读恒为 `block_size`**。

### 2.4 `LoadRemote` 是一块一个 job

`WorkerJob::LoadRemoteForForegroundRead { block_index, block_base, read_len }`，
executor 里 `read_remote_window` 拉 `max(read_len, block_size)`，装第 0 块，额外块
走 `try_insert_ready`（不驱逐、FIFO 满即丢，flush 覆盖的块跳过）。

### 2.5 大读旁路

`should_bypass_read`：`length >= large_read_bypass_bytes`（64 KiB）且整段无 flush
覆盖、无「非 clean」resident 块 → 整笔直发，不占位、不安装、不预取。resident 里的
clean 块不阻止旁路，只是被忽略、跟着整段重读。

## 3. 目标

读路径改成：

```text
read_locked
  -> 旁路判定（不动）
  -> 块对齐：起点向下对齐、终点向上对齐到 4 KiB
  -> 把对齐后的整段一次性交给 AtIo.read_at
     （DiskSession 自己按 64 KiB 业务上限拆帧，cache 不拆）
  -> 数据回来后按 4 KiB 切块，装 resident
  -> 按 touched 区间返回给调用方
```

## 4. 本轮拍板的取舍

1. **只在整笔都 miss 时走整段**。请求覆盖的块在 resident 和 flush 里都缺，才把
   对齐范围一次发出去；不做投机预读。
2. **部分命中时回退块裁决，但缺失部分仍合并成一笔**。起点取最低缺失块的
   `block_base`，终点取最高缺失块的 `block_base + block_size`；**中间的 flush
   覆盖块照读**（多为几 KiB 的 over-read），回来后再用 overlay 盖回去。
3. **安装是 best-effort**。数据已经拿在手里，装不进 resident 只影响下次命中，
   不影响本次返回。
4. **预取不动**。`readahead_len` 的语义、窗口大小、触发条件都不改。
5. **大读旁路不动**。旁路成功时仍然是整笔原样给网络、不占位、不安装。
6. **不对单次整段读设上限**。128 KiB 就是 2 帧，1 MiB 就是 16 帧，交给
   `DiskSession` 拆；如果后续实测发现长段拉高尾延迟，再单独加 cap。

## 5. 工作内容

1. **read_locked 整段规划**：新增一次整体分区（resident / flush / 都缺），决定走
   整段还是逐块。
2. **整段读 job**：新增 `LoadRemoteRange`，一次 `read_at` 覆盖对齐范围。
3. **装填**：整段返回后按 4 KiB 切块装 resident；被 flush 覆盖的块不装、只
   overlay；resident 已 Ready 的块跳过。
4. **回填调用方**：整段缓冲按 touched 区间拷进调用方 buffer。
5. **失败回滚**：整段读失败时撤销本次插入的所有 `LoadingRemote` 占位。
6. **测试与文档**：见第 6、7 节。

## 6. 实现细节

### 6.1 入口分区与判定

- 复用 `touched_blocks()` 的结果，逐块分类：`Ready` / `LoadingRemote` /
  `FlushCovered` / `Missing`。
- 出现 `LoadingRemote` → 维持现有等待逻辑（等 `block_local_changed`）。
- 全部 `Missing` 且块数 ≥ 2 → 整段路径。
- 其余情况（有 Ready / FlushCovered）→ 逐块路径，缺失块按 4 条的规则合并。

### 6.2 对齐

- `span_base = first_missing.block_base`（天然 4 KiB 对齐）；
- `span_end = last_missing.block_base + block_size`；
- 不向前/向后多扩一个块：缺口定义已经是块粒度，扩出去就是纯 over-read。
- 读越界由 `DiskSessionAtIo::read_at` 处理（尾部按可见长度清零），与逐块路径一致。

### 6.3 缓冲与回填

- 整段路径：分配 `span_len` 的缓冲，读回来后按 `touched` 的区间拷进调用方
  `buffer`。调用方 buffer 只有在请求本身块对齐时才可能整段等于 span，这时可以
  直接读进 `buffer`（零拷贝）；未对齐时走 span + 一次 `copy_from_slice`。
- 逐块路径：维持现在的 `touched.copy_from_block`。

### 6.4 装填

- 占位：对每个要安装的块调 `prepare_resident_slot_for_insert`；
  - `Reserved` → 插 `LoadingRemote` 占位，进安装集合；
  - `FlushDirtyVictim` → 先按现有逻辑提交 flush、清 dirty，再重试一次；
  - `Wait` → 该块**跳过安装**（数据仍然返回），不阻塞整段。
- 安装：整段数据回来后在 state 锁内逐块 `finish_remote_load`；被 flush 覆盖的块
  不安装，改为 overlay；resident 已 Ready 的块直接跳过。
- 不做驱逐式安装：整段路径不为了装 32 块去驱逐 32 个 victim；装不下就是没缓存。

### 6.5 flush 覆盖块

- 整段路径：整段数据落地后，对覆盖块执行与 `read_flush_block` 相同的 overlay
  （锁内把 pending/inflight 拷进该块切片），保证返回的是 flush 的权威视图。
- 逐块路径：`read_flush_block` 保持现状（首尾缺口一次读、scratch 回填、不安装）。
- 任何情况下都不把远端返回的字节直接当成 flush 覆盖块的最终内容。

### 6.6 与旁路、预取、大读阈值的边界

- 旁路判定先于本条规则，且不改；`length >= 64 KiB` 且左侧干净时整笔直发。
- 预取只在逐块路径里继续生效；整段路径不参与 `last_read_end` 的推进。
- 整段路径同样受 `HeavyIoGate(global/right = 4)` 约束。

### 6.7 失败回滚

整段读失败时：

1. 撤销本次插入的所有 `LoadingRemote` 占位（`abort_remote_load`），否则这些块永久
   停在 loading；
2. 唤醒 `state_changed / block_local_changed / resident_admission_changed`；
3. 把错误返回给调用方，下次读可以重试。

## 7. 测试工作

### 7.1 单元 / 集成

1. 冷 cache 读 128 KiB → 远端 2 笔 64 KiB（或 1 笔 128 KiB，取决于 `DiskSession`
   之外的测试 AtIo 记录），resident 装进 32 块，数据正确；
2. 冷 cache 读 31 KB（首尾块内非对齐）→ 一次对齐到块的读，首尾块整块安装；
3. 部分命中：前 2 块 resident、中间 1 块 flush 覆盖、其余 miss → 只对缺失跨度发
   一笔，flush 块内容仍来自 flush overlay，不来自远端；
4. FIFO 满导致装不下 → 仍然是一笔整段读，数据正确（验证不依赖安装）；
5. 整段读失败 → 占位被撤销，下一次读能重新加载（防止旧 bug 复现）；
6. 旁路不受影响：≥64 KiB 且左侧干净时仍然是一次直发、不产生 resident 占位；
7. 预取不受影响：4 KiB 整块顺序读仍然按 32 KiB 窗口拉取。

### 7.2 端到端

- L3（2 Mbps 双向、压缩关）读写盘，C2 与 C4 交替各 10 轮，比较 `auth→volume`；
- 目标：C2 的 +225 ms 收敛到 ±50 ms 以内；
- 同时确认 C1/C3（压缩开）、只读盘 C5–C8 不退化。

### 7.3 回归命令

```bash
cd cache && cargo test
cd windows/host-media && cargo test
cd windows/rust-cli && cargo test
```

## 8. 文档工作

- `docs/projects/cache/orchestration.md`：读路径补「整段下发」分支；
- `docs/projects/cache/worker.md`：新增 `LoadRemoteRange` job 与角色分工；
- `docs/projects/cache/usage-model.md`：读路径第 3–4 步按新行为改写；
- `cache/cache-SDK文档.md`：读路径与 `AtIo` 语义（任意长度由下层拆帧）；
- `docs/validation/cache-flush-unification-regression-2026-12-01.md`：补本轮前后对比。

## 9. 开发原则

1. **极简核心原则**：只新增一条「块对齐整段读」路径，不加投机预读、不加第二个
   resident 入口、不改块模型；预取和旁路都不动。
2. **激进更新原则**：整段路径一旦验证有效，就把逐块路径收敛成它的退化情况，
   不保留两套并行的远程读实现。
3. **单一来源原则**：块状态只由 resident 持有，flush 覆盖只由 flush 提供；整段
   读只负责「把区域拉回来」，不缓存、不判断权威性。
4. **边界检查原则**：对齐在 `read_locked` 入口完成；越界交给 `DiskSessionAtIo`；
   整段长度不做二次拆分，由传输层按 64 KiB 拆帧。
5. **结构重构与层次依赖原则**：cache 只调 `AtIo.read_at(offset, len)`，不感知帧；
   装填仍在 orchestration，flush overlay 仍走 flush 层，依赖方向不变。
6. **删除优先原则**：整段路径落地后，删掉 `LoadRemote` 里为「一块一 job」保留的
   临时分支和对应测试期望，不留下两套语义。
7. **测试覆盖原则**：整段/部分命中/装不下/失败回滚/旁路/预取六类都要有确定性
   用例，再加 L3 端到端前后对比。
8. **文档跟随实现原则**：orchestration、worker、usage-model、SDK 同步，
   写清「谁对齐、谁发送、谁装填、失败谁回滚」。
9. **语言风格原则**：统一用 `span`（对齐后的整段）、`missing run`（连续缺失块）、
   `touched block`、`install`、`overlay`；不用「预取」「缓存块读」混指整段读。

## 10. 明确不改

- 4 KiB 块大小、FIFO/LRU 容量、admission 策略；
- `readahead_len` 的触发条件与窗口大小；
- `large_read_bypass_bytes` 的判定与旁路语义；
- flush 的 TTL、容量、派发、ack 语义；
- `HeavyIoGate` 的并发预算。

## 11. 验收

1. 冷 cache 128 KiB 读只产生 2 笔 64 KiB（或 1 笔 128 KiB）远端读，不再是 32 笔；
2. 31 KB 读只产生 1 笔对齐到块的远端读；
3. 部分命中时缺失跨度合并成一笔，flush 覆盖块的内容仍来自 flush；
4. 整段读失败不留下 `LoadingRemote` 占位；
5. L3 压缩关读写盘的 `auth→volume` 与直通差距收敛到 ±50 ms 内；
6. 压缩开、只读盘、顺序写、预览四组不退化。

## 12. 实施记录（2026-12-01）

### 12.1 已落地

- `Cache::read_locked` 在逐块路径之前先尝试 `read_span_touched_blocks`：锁内分区，
  至少两个块在 resident 和 flush 都缺失、且没有 `LoadingRemote` 时，取
  「首个缺失块 base → 末个缺失块 end」整段，一次 `AtIo.read_at`；
- 回来后按 4 KiB 切块：`try_insert_ready` best-effort 安装，flush 覆盖块改成
  overlay 视图，其余直接从 span 拷进调用方 buffer；
- 落在 span 之外的块（首尾的 resident/flush 命中）仍走原逐块路径；
- 单块请求直接短路，不进入整段判定；
- 整段路径不插占位，所以失败没有需要回滚的状态。

新增测试：整段 128 KiB 一笔、未对齐 31 KB 对齐成一笔、中间 flush 覆盖块仍以
flush 为准、FIFO 满时仍然一笔、整段读失败后可重试。`cache` 95 个测试通过。

### 12.2 线上验证

L3 压缩关 r10，同一段元数据（磁盘偏移 1601536 起）：

| | 线上读请求 |
| --- | --- |
| 改前 cache | 16 × 4096 |
| 改后 cache | 32768 + 24576（2 笔） |
| 直通 | 2 × 31232 |

请求数已经和直通一致。

### 12.3 端到端（L3，各 10 轮，`auth→volume` 中位）

| 条件 | 改前 | 改后 |
| --- | --- | --- |
| 压缩关 C2 cache | 2760 ms | 2724 / 2743 ms |
| 压缩关 C4 直通 | 2535 ms | 2544 / 2551 ms |
| 差距 | +225 ms | +180 ~ +192 ms |
| 压缩开 C1 cache | – | 2040 ms |
| 压缩开 C3 直通 | – | 2054 ms |

压缩开侧持平（cache 还快 14 ms），没有引入退化；但压缩关的差距只从 +225 收到
+180，**没有达到 ±50 ms 的验收目标**。

### 12.4 剩余差距在哪

`ydcap` 里 C2 有若干笔 **4 KiB 元数据读实际取了 32 KiB**（readahead 窗口），
每笔 135 ms；直通读同样的 4 KiB 只要 17 ms。挂载过程中出现 3 次，约 +350 ms，
其中一部分被后续命中抵消，剩下的大约就是这 +180 ms 的主体。

### 12.5 更重要的结论：这套链路上请求数根本不是瓶颈

上面那句“下一个瓶颈是预取窗口”只对了一半。真正的问题在测量方法：

- 我把「每笔 4 KiB 请求耗时 17 ms」当成了 RTT。但在 2 Mbps 下，4 KiB 的**传输时延**
  就是 16.4 ms，实测 17 ms 说明每笔请求几乎全部时间都花在把字节推上链路，
  虚拟网卡的**传播时延**接近 0。
- 16 × 4 KiB ≈ 262 ms、2 × 31 KB ≈ 254 ms：字节相同，时间就相同。所以在这条链路上
  把 16 笔合成 2 笔本来就换不来时间，这正是整段读“没有收益”的原因。
- 换句话说 L3（2 Mbps、无延时）是**带宽受限**模型，不是公网模型。公网是
  「传播时延 20–50 ms + BDP 数 MB」的组合，只有那时请求数、窗口大小和并发才主导。

完整分析见
[`cache-read-span-and-link-model-2026-12-01.md`](../../../validation/cache-read-span-and-link-model-2026-12-01.md)。

给链路加上 30 ms 单向延时、带宽提到 1 Gbps（BDP ≈ 7.5 MB）后，结论直接反转：

| 10 轮中位 | C2 cache | C4 直通 |
| --- | ---: | ---: |
| `auth→volume` | **3162 ms** | 5098 ms |
| `disk→volume` | **1308 ms** | 3036 ms |

cache 反超 1.6×（识别窗口 2.3×），才是“少请求”真正兑现的场景。

因此后续链路分两种，并且各自再跑 C→S / S→C 单向变体：

| 型号 | 参数 | 性质 |
| --- | --- | --- |
| L3 | 2 Mbps，无延时 | 带宽受限 |
| L4 | 200 Mbps，60 ms 单向延时（BDP ≈ 3 MB） | 传播受限 |
| L1 / L2 | L4 参数但只限一个方向 | 方向性 |

L4 实测（5 轮中位，`auth→volume`）：C2 cache 5748 ms 对 C4 直通 9890 ms（1.72×）；
只限 S→C 是 3280 对 5074，只限 C→S 是 3280 对 5126。窗口内请求数 cache 41、
直通 77，传输时延两边都只有 ~32 ms，链路利用率 0.3%–1.0%，时间是纯往返。

分析时必须把**传播时延**（单程 delay × 2）和**传输时延**（bytes / rate）分开，
再算链路利用率或画时序图，否则分不清慢在排队、带宽还是 RTT。

预取窗口已在 L4 上验证：`block, block, 2x, 4x, 8x` 的保守梯子比
`block, 4x, configured` 慢（双向 6233 vs 5748 ms，单向 +200 ms 左右），因为在传播受限
链路上多一次预取就是一个 60–120 ms 往返。L3 上保守梯子只快 1%–4%，在噪声内。
结论是预取应该偏激进，若要兼顾两种链路，应让窗口跟随实测 RTT/吞吐（BDP）而不是
固定梯子。
