# flush

## 定位

`flush` 位于 `cache/src/flush/`，是 cache 唯一的脏数据层和唯一的远端写出口。

`flush` 同时承担范围存储、范围排队、远端写出口、ack/失败重试，以及冷写暂存、TTL 合并和局部写合并，保证**读写一致性**和**数据权威来源唯一**。

一个字节在任一时刻只属于 resident dirty、flush pending、flush inflight 或远端
之一，不存在第二份 staging buffer 或第二套写队列。

## 组件职责

`flush` 负责：

- 持有 pending dirty ranges（已接收、未写远端），每个范围由若干连续分段组成
- 持有一批 inflight ranges（正在写远端）
- 每个范围的 `first_seen` / `due_at` / `retry_at` / `failures` / `submit_seq` 和 pending 字节计数
- 判断提交范围是否与 inflight 重叠
- 把新提交合并进 pending：相邻/重叠合并，后提交覆盖先提交，TTL 取最早；
  无覆盖的相邻追加只移动/切分分段引用，部分覆盖产生的裁剪片段做有界紧凑复制
- 按 `due_at` 和最老优先选择本轮派发的范围；处于失败退避中的范围要等到 `retry_at`
- ack 后立即删除该范围并释放容量，本地权威性立刻失效
- 失败时把范围退回 pending，保留数据与 `first_seen`，按失败次数设置
  `retry_at` / `due_at`（10ms、20ms、40ms……上限 1s）
- 为读路径提供 pending/inflight 数据 overlay 和缺口

它不负责：

- resident 2Q、块安装、admission、readahead
- 块映射和块大小
- 远端 I/O 的实际执行（由 send worker 调 execution）；字节展平也只发生在 send worker
- 文件介质、临时目录或崩溃恢复

## 数据结构

```text
pending       : Vec<FlushRange>  // 按 start 升序，互不重叠且不相邻
inflight      : Vec<FlushRange>  // 同一批内互不重叠
pending_bytes : usize            // pending 总字节数，容量判断用
next_submit_seq : u64
capacity_waiters : usize         // 正在等 pending 容量释放的前台提交者数
producer_capacity_pressure : bool // 后台扫描因容量停下时的一次性派发压力
```

`FlushRange`：

| 字段 | 说明 |
| --- | --- |
| `start` | 首段起点；`end()` 是末段终点，`start..end()` 是所有分段覆盖的连续跨度 |
| `segments` | `Vec<FlushSegment>`；每段持有 `start` / `data: Arc<[u8]>` / `offset` / `len` / `submit_seq`，按起点升序且首尾相接 |
| `due_at` | 最早允许派发的时刻；合并取范围内最早值，后写不延长 |
| `first_seen` | 第一次提交的时刻；诊断最老 pending 年龄 |
| `submit_seq` | 提交顺序；合并取最大值，覆盖时按它从小到大写入 |
| `failures` | 连续远端写失败次数；`requeue` 时递增 |
| `retry_at` | 失败退避后的最早重试时刻；`None` 表示没有失败历史 |

`FlushRange` 不再持有单一 `data: Arc<[u8]>`。提交时每段数据转成一个 `Arc`；无覆盖的
相邻追加只移动或切分 `FlushSegment` 的引用，完全覆盖直接丢弃旧段，都不复制底层字节。
部分覆盖产生的 left/right 裁剪片段由 `FlushSegment::compact_slice` 复制保留字节：复制后
`data.len() == len`、`offset == 0`，使 `pending_bytes` 与实际保留的内存一致，避免一个
小碎片继续保住整块旧缓冲。4096 个相邻块依次提交时，旧分段的 `data` 指针仍然稳定。
需要连续字节时（send worker 真正写远端前）调用 `flatten()` 做一次线性展平；
`overlay_block` 按分段直接拷贝，不需要展平。

pending 与 inflight 之间也不重叠：与 inflight 重叠的新提交必须先等待 inflight ack。

## 派发策略

`FlushPolicy`：

- `Immediate`：`due_at = now`，不等合并窗口；
- `Hold { ttl }`：`due_at = now + ttl`，在窗口内等待后续写合并。

策略只决定 `due_at`。失败退避另由 `retry_at` 约束：`ready_at() = max(due_at, retry_at)`，
即使 `force` 也不能越过尚未到期的 `retry_at`。

写路径的取舍：

| 场景 | 策略 |
| --- | --- |
| resident miss 且写覆盖整块 | `Immediate` |
| large write 旁路（`large_write_bypass_bytes`） | `Immediate` |
| resident miss 的局部写 | `Hold { flush_merge_ttl }` |
| resident dirty victim、后台 snapshot | `Hold { flush_merge_ttl }` |

### 为什么没有 `flush_immediate_bytes`

`Immediate` 只由两件事决定：写是否覆盖整块、请求是否达到
`large_write_bypass_bytes`。不再单设一个 "多大的写直接下发" 阈值：它只会在这两条
路径上生效，等于把同一个门槛表达两遍，违反单一来源。需要放宽 "一笔大写到多大就
不再等合并窗口" 时，调整 `cc bigwrite=` 即可。

同理，dirty victim 和后台 snapshot 一律走 `Hold`：这些数据已经安全落在 flush
pending，等待合并窗口只会减少后续远端写次数；真要立刻下发时用 `flush_and_wait()`。

## 容量与派发条件

- `flush_pending_limit_bytes`：pending 字节上限。提交会先等 inflight 重叠解除，
  再等容量：`pending_bytes > 0 && pending_bytes + new > limit` 时阻塞，并唤醒
  scheduler 先发最老范围。单个超过上限的提交在 pending 为空时直接放行，避免
  永久阻塞。前台等待容量的提交者计入 `capacity_waiters`。
- 后台扫描遵守同一个上限：容量不足时停止本轮，并置一次性的
  `producer_capacity_pressure`。扫描不是等待线程，不增加 `capacity_waiters`；
  这个压力只要求 scheduler 下一次选批至少派发一个最老范围。
- scheduler 只在 `inflight == 0` 时派发，选择顺序是 `due_at` 最老优先：
  1. `force_flush_requested`（`flush_and_wait` / quiesce）时忽略 TTL；但处于失败
     退避中的范围仍要等到 `retry_at`；
  2. 否则先选 `ready_at() <= now`（TTL 与退避都到期）的范围；
  3. pending 超过上限时，额外从最老范围开始选，直到释放够容量；
  4. 有前台容量等待者（`capacity_waiters > 0`）或后台扫描压力
     （`producer_capacity_pressure`）时，即使 pending 只是等于上限，也至少派发
     一个最老范围，避免提交/扫描白等一个合并窗口。
- 压力驱动下如果因为所有范围都在失败退避中而选不出任何范围，`take_batch` 会清掉
  一次性后台压力并返回空；scheduler 随后按 `next_due_in` 等到 `retry_at`，不会空转。
- `flush_batch_max_bytes` 是单批软上限：单个超大范围整段发出，不拆分。
- pending 在 `submit` 时已经合并过相邻范围，派发阶段不需要再次合并。
- 派发有 inflight 时按 `dirty_scan_interval` 等待，ack 会主动唤醒 scheduler；
  inflight 为空时等待时间取 `min(dirty_scan_interval, next_due_in)`，其中
  `next_due_in` 已经包含 `retry_at`。

## 对外接口

| 接口 | 说明 |
| --- | --- |
| `submit(start, data, policy, now)` | 合并进 pending；调用方保证已无 inflight 重叠 |
| `overlaps_inflight(start, end)` | 提交前检查是否需要等待 |
| `pending_bytes()` | 容量判断 |
| `has_overlap(start, end)` | 读路径和 large read 旁路判断左侧是否有数据 |
| `block_has_data(block_base, len)` | 某块是否被 flush 覆盖 |
| `overlay_block(block_base, target)` | 按分段把 pending/inflight 数据覆盖到块缓冲，返回远端缺口 |
| `take_batch(now, force, limit, batch_max)` | 选取到期/最老范围移入 inflight；force 仍尊重 `retry_at` |
| `next_due_in(now)` | scheduler 的等待时间；按 `max(due_at, retry_at)` 取最早的就绪时刻 |
| `ack(start, len)` | 远端写成功后立即删除该范围 |
| `requeue(start, len, now)` | 远端写失败后把这一段退回 pending，并设置下一次 `retry_at` |
| `begin_capacity_wait()` / `end_capacity_wait()` | 前台容量等待者计数 |
| `begin_producer_capacity_pressure()` | 后台扫描因容量停下时置一次性派发压力 |
| `is_idle()` / `covered_blocks(block_size)` | quiesce 判定和 dirty 统计 |
| `oldest_pending_age(now)` / `due_range_count(now)` | 诊断 |

## 数据链

1. 写 resident miss、resident dirty victim、large write 旁路都构造 `(offset, data)` 范围。
2. 提交前检查 inflight 重叠；重叠则等待，直到 send worker ack。
3. 再检查 pending 字节容量；超限则先让 scheduler 派发最老范围。
4. 范围并入 pending；重叠的旧范围被新数据覆盖，相邻范围合并，`due_at` 取最早；
   无覆盖追加只移动/切分分段引用，裁剪片段做紧凑复制。
5. scheduler 选到期/最老范围移入 inflight 并派发 send job。
6. send worker 先 `flatten()` 一次，再按范围调用 `right.write_at`。
7. ack 成功后立即从 inflight 删除并释放容量；失败则 `requeue`，保留数据和
   `first_seen`，按失败次数设置 `retry_at`，在退避到期前不会再次派发。

## 控制链

- 前台只做 `submit`、等待 inflight 重叠解除和等待容量释放；不在前台展平分段。
- scheduler 负责批次选择，不阻塞等待；遇到 inflight 重叠就下一轮再试；容量压力下
  至少派发一个最老范围，全在退避中则按 `next_due_in` 等待。
- send worker 只执行一个范围，不解释业务状态；写远端前才 `flatten()`。
- 所有 ack/requeue 都会同时唤醒前台等待者、scheduler 和容量等待者。

## 逻辑链

- 远端写只有一个出口：flush send worker。
- 单批 inflight 内的范围互不重叠：与 inflight 重叠的提交在前台等待解除。
  scheduler 每次 `take_batch` 按 `due_at` 最老优先选多个范围移入 inflight，累计到
  `batch_max_bytes` 软上限；单个范围超过上限时整段发出，不拆分。
- pending 合并保证后写覆盖先写，TTL 只取最早，后写不延长；无覆盖追加只移引用，
  裁剪片段做紧凑复制，避免小碎片保住整块旧缓冲。
- 失败范围按 `retry_at` 有界指数退避，force 也不能提前重派。
- 读优先左侧：pending/inflight 覆盖的字节在 state 锁内按分段拷贝进块缓冲，不读远端。
- ack 立即删除并释放容量；ack 之后的新读 miss 走远端，不需要 reader 生命周期。

## 读路径语义

- 读 resident miss 且 flush 覆盖该块时，走 `LoadFlushForForegroundRead`：
  - `overlay_block` 在 state 锁内按分段把 pending/inflight 数据拷进块缓冲；
  - 未被覆盖的缺口读远端；
  - flush 返回的是**请求块的权威视图**，不安装 resident、不记录 hit、不做 admission；
  - 前台再用 `touched.copy_from_block` 裁剪出本次请求区间返回左侧；
  - 是否安装 resident 由 resident/读策略决定，当前保持“不安装”。
- **块内多段缺口只发一次远端读**。`overlay_block` 返回的缺口可能不止一段（flush
  只覆盖块中间一段时，两端都是缺口）。逐段读会把一次块读拆成 N 次往返，在高延迟
  链路上代价远大于多读几百字节；所以实际做法是读 `[first_gap, last_gap)` 到临时
  缓冲，再按缺口回填块。取舍是：往返恒为 1 次，最多多读一个块内被 flush 覆盖的
  字节；不填洞、不合成数据。
- 因为拷贝和 `ack` 在同一把 state 锁内，ack 之后读仍然拿到的是已经拷好的数据，
  不会出现“范围没了但数据还没落远端”的窗口。

## 512 字节冷写

```text
写 512 字节
  -> resident miss，submit(Hold { ttl })
  -> flush pending 合并相邻/重叠的局部写
  -> TTL 到期：take_batch 派发
  -> flush 写 512 字节（或合并后的连续范围）到远端
  -> 不读整块、不写整块
```

`DiskSession` 接受任意 offset/length，因此 flush 不需要页级 RMW，也不填洞。

## 职责范围

- 只负责范围排队、TTL、容量、合并、派发、远端写和 ack。
- 不持有块状态，不感知 resident 内部结构。
- 不引入文件后端、临时目录、reader 生命周期或崩溃恢复。

相关编排与执行语义见：

- [orchestration.md](./orchestration.md)
- [worker.md](./worker.md)
- [execution.md](./execution.md)
