# flush

## 定位

`flush` 位于 `cache/src/flush/`，是 cache 唯一的脏数据层和唯一的远端写出口。

它替换了旧 `temp` 与 `pre_write`：

- 旧 `temp` 提供范围存储、范围排队、远端写出口、ack/失败重试；
- 旧 `pre_write` 提供冷写暂存、TTL 合并、局部写合并；
- 现在 `flush` 同时承担两者，保证**读写一致性**和**数据权威来源唯一**。

一个字节在任一时刻只属于 resident dirty、flush pending、flush inflight 或远端
之一，不存在第二份 staging buffer 或第二套写队列。

## 组件职责

`flush` 负责：

- 持有 pending dirty ranges（已接收、未写远端）
- 持有一批 inflight ranges（正在写远端）
- 每个范围的 `first_seen` / `due_at` / `submit_seq` 和 pending 字节计数
- 判断提交范围是否与 inflight 重叠
- 把新提交合并进 pending：相邻/重叠合并，后提交覆盖先提交，TTL 取最早
- 按 `due_at` 和最老优先选择本轮派发的范围
- ack 后立即删除该范围并释放容量，本地权威性立刻失效
- 失败时把范围退回 pending，保留原 `due_at` 以便尽快重试
- 为读路径提供 pending/inflight 数据 overlay 和缺口

它不负责：

- resident 2Q、块安装、admission、readahead
- 块映射和块大小
- 远端 I/O 的实际执行（由 send worker 调 execution）
- 文件介质、临时目录或崩溃恢复

## 数据结构

```text
pending       : Vec<FlushRange>  // 按 start 升序，互不重叠且不相邻
inflight      : Vec<FlushRange>  // 同一批内互不重叠
pending_bytes : usize            // pending 总字节数，容量判断用
next_submit_seq : u64
```

`FlushRange`：

| 字段 | 说明 |
| --- | --- |
| `start` | 绝对起始偏移 |
| `data` | `Arc<[u8]>`；提交给 send worker 时只复制句柄 |
| `due_at` | 最早允许派发的时刻；合并取范围内最早值，后写不延长 |
| `first_seen` | 第一次提交的时刻；诊断最老 pending 年龄 |
| `submit_seq` | 提交顺序；合并取最大值，覆盖时按它从小到大写入 |

pending 与 inflight 之间也不重叠：与 inflight 重叠的新提交必须先等待 inflight ack。

## 派发策略

`FlushPolicy`：

- `Immediate`：`due_at = now`，不等合并窗口；
- `Hold { ttl }`：`due_at = now + ttl`，在窗口内等待后续写合并。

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
  永久阻塞。
- scheduler 只在 `inflight == 0` 时派发，选择顺序是 `due_at` 最老优先：
  1. `force_flush_requested`（`flush_and_wait` / quiesce）时忽略 TTL，全选；
  2. 否则先选 `due_at <= now` 的范围；
  3. pending 超过上限时，额外从最老范围开始选，直到释放够容量。
- `flush_batch_max_bytes` 是单批软上限：单个超大范围整段发出，不拆分。
- pending 在 `submit` 时已经合并过相邻范围，派发阶段不需要再次合并。
- 派发有 inflight 时按 `dirty_scan_interval` 等待，ack 会主动唤醒 scheduler；
  inflight 为空时等待时间取 `min(dirty_scan_interval, next_due_in)`。

## 对外接口

| 接口 | 说明 |
| --- | --- |
| `submit(start, data, policy, now)` | 合并进 pending；调用方保证已无 inflight 重叠 |
| `overlaps_inflight(start, end)` | 提交前检查是否需要等待 |
| `pending_bytes()` | 容量判断 |
| `has_overlap(start, end)` | 读路径和 large read 旁路判断左侧是否有数据 |
| `block_has_data(block_base, len)` | 某块是否被 flush 覆盖 |
| `overlay_block(block_base, target)` | 把 pending/inflight 数据覆盖到块缓冲，返回远端缺口 |
| `take_batch(now, force, limit, batch_max)` | 选取到期/最老范围移入 inflight |
| `next_due_in(now)` | scheduler 的等待时间 |
| `ack(start, len)` | 远端写成功后立即删除该范围 |
| `requeue(start, len)` | 远端写失败后把这一段退回 pending |
| `is_idle()` / `covered_blocks(block_size)` | quiesce 判定和 dirty 统计 |
| `oldest_pending_age(now)` / `due_range_count(now)` | 诊断 |

## 数据链

1. 写 resident miss、resident dirty victim、large write 旁路都构造 `(offset, data)` 范围。
2. 提交前检查 inflight 重叠；重叠则等待，直到 send worker ack。
3. 再检查 pending 字节容量；超限则先让 scheduler 派发最老范围。
4. 范围并入 pending；重叠的旧范围被新数据覆盖，相邻范围合并，`due_at` 取最早。
5. scheduler 选到期/最老范围移入 inflight 并派发 send job。
6. send worker 按范围调用 `right.write_at`。
7. ack 成功后立即从 inflight 删除并释放容量；失败则退回 pending 等下一轮。

## 控制链

- 前台只做 `submit`、等待 inflight 重叠解除和等待容量释放。
- scheduler 负责批次选择，不阻塞等待；遇到 inflight 重叠就下一轮再试。
- send worker 只执行一个范围，不解释业务状态。
- 所有 ack/requeue 都会同时唤醒前台等待者、scheduler 和容量等待者。

## 逻辑链

- 远端写只有一个出口：flush send worker。
- 重叠范围不会同时在飞：提交阻塞 + inflight 单批。
- pending 合并保证后写覆盖先写，TTL 只取最早，后写不延长。
- 读优先左侧：pending/inflight 覆盖的字节在 state 锁内拷贝进块缓冲，不读远端。
- ack 立即删除并释放容量；ack 之后的新读 miss 走远端，不需要 reader 生命周期。

## 读路径语义

- 读 resident miss 且 flush 覆盖该块时，走 `LoadFlushForForegroundRead`：
  - `overlay_block` 在 state 锁内把 pending/inflight 数据拷进块缓冲；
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
