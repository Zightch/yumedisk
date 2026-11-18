# “缓存中”标志语义简化与卡住排查 TODO

状态：方案已定，未开始实现（2026-11-18）。

## 现象

网络盘卡片上的“缓存中”一直显示，但磁盘和网卡都没有读写/网络活动；分不清是脏块刷不出去、
被什么卡住，还是显示/状态更新问题。

## 当前判定链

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

快照是实时查询的，后台 100 ms 轮询、值变化才发事件，所以“UI 不刷新”基本可以排除；
持久显示意味着上面的计数一直为真。

## 目标语义（已定）

**只要还有没写到远端的数据，就是“缓存中”**；不去猜“最近有没有写过”。

```
busy = pending_write_fragments > 0
    || resident_dirty_blocks > 0
    || temp_live_blocks > 0
    || pre_write_blocks > 0
```

也就是 `has_unflushed_writes` 本身，直接作为显示值。

- **去掉 `last_write_activity_ms` 的 2 秒保持窗口**。它是为了压掉持续写入时脏块计数在
  flush 间隙的闪烁，属于显示平滑，不是状态。去掉后也消除了墙钟回拨导致的长亮
  （现在是 `saturating_sub`，时间往回调就一直是 `0 < 2000`），以及最后一次写之后多亮 2 秒。
- **去掉 `active_temp_op_count`**。它统计的是在飞的 temp 操作，不是脏数据本身：
  - flush 中的 temp 已由 `temp_live_blocks` 覆盖；
  - snapshot 中的 resident 脏块已由 `resident_dirty_blocks` 覆盖；
  - pre-write 排空期间仍计入 `pre_write_blocks`；
  - 只有 `DeadPendingDelete` 的删除操作会单独让它为真，而那时已经没有脏数据，属于误报。
- **`pending_write_fragments` 保留**：数据还在 staging、没进媒体，同样属于“没写到远端”；
  eject 判定 `has_unflushed_writes` 已经把它算进去。
- **闪烁只在 UI 处理**：cache 只给当前现状最真实的结果；前端需要的话做 debounce /
  最短显示时间（例如 300–500 ms），不在后端状态里带时间窗。
- `last_write_activity_ms` 保留为诊断时间戳（改为单调时钟），不再参与 busy 判定。

判定简化之后，下面 D 类“保持窗口导致的长亮”会直接消失。

## 仍可能导致长时间亮的状态

### A. `pending_write_fragments` 卡住（BackendRust 提交失败不重试）

- `host_stage_write` 成功后 `backlog.pending += 1`（callbacks.rs:188-195）。
- 提交线程 `run_commit_loop` 调 `commit_disk_runtime_staging`；返回 false 时只写一条日志，
  **既不重试也不丢弃记录**（dispatch.rs 的 commit loop）。
- `commit_disk_runtime_staging` 在两个位置会失败：
  - 等 `media_readers` 归零超时（2 s），或 `media.instance.take()` 得到 `None`（生命周期
    切换窗口）→ 直接 `return false`，记录和 pending 都留在原地（staging.rs:113-120）；
  - `media.write_locked` 任意错误 / 越界 → 记录 `put_record_locked` 放回，pending 不减。
- 之后没有任何重试路径，只有 `WriteFinalRejected` 或删除磁盘会回收。
- 现象：网卡/磁盘完全没活动（失败的那笔提交已经结束）；cache 计数可能全为 0。

### B. cache 侧计数卡住

- `temp_live_count > 0` 且 flush 一直失败：失败后 temp 仍是 `Alive`，调度线程会反复重试
  （通常会有网络活动或错误日志）；
- `pre_write_count > 0` 且 temp 槽位一直不够（`temp_slots` 默认 384）：TTL 到期也排不出去；
- resident 脏块 / `pending_patches` 等待 snapshot 写或远端 load；若对应的 worker 停住，
  计数不动；
- `active_temp_op_count > 0`：某个 job 取了 reservation 但没完成（worker 线程死亡、卡在
  `execute_right_write` / `execute_right_read`，或前台等待的 condvar 永远不被唤醒）。
- 若 `send_queue_depth > 0` 且 `oldest_send_job_age_micros` 持续增长，说明 send worker
  已经不干活（死线程或 4 个 heavy-IO permit 全被卡住的写占满）。

### C. 数据面请求永远没有响应

- `GatewayResponseFuture::recv()` 没有超时（gateway_connection.rs:160-165），
  心跳是独立请求，连接看起来仍然健康。
- 服务端在 `admittedBeforeClose && sessionClosed` 时会**故意丢弃**已准入请求的响应
  （server/internal/sessionio/runtime.go 的 runDataWorker）。
- 一旦某笔 WriteAt 的响应丢了，持有它的 cache flush / commit 就永远等下去：
  `active_temp_op_count` / `pending` 卡住，之后没有新的网络活动。
- 区分特征：网络诊断 `pending_request_count > 0`、`oldest_request_age_micros` 持续增长，
  `oldest_request_operation` 是 WriteAt/ReadAt。

### D. 2 秒保持窗口 + 墙钟回拨（显示侧，简化后消失）

- 当前 `is_write_busy` 用 `SystemTime` 毫秒和 `last_write_activity_ms` 相减并
  `saturating_sub`；时间向后跳后 `now - last = 0 < 2000`，标志会一直保持到墙钟追上
  `last + 2s`。VM 挂起/恢复、时间同步后更容易出现。
- 按目标语义去掉保持窗口后，这条路径不再存在。

## 现场怎么抓

短期（不改代码）可以先 `diag start` → 复现 → `diag stop`，看 YDDR 快照：

- `CACHE`：dirty_block_count / temp_live_count / pre_write_count /
  temp_flush_in_flight_count / exec/send 队列深度与最老年龄 / heavy_io_*_in_flight；
- `NETWORK_DISK_SESSION`：pending_request_count / oldest_request_age_micros /
  oldest_request_operation；
- `BACKEND`：response/notice 队列深度、AppKernel 计数；
- 线程栈：`cache-scheduler-worker`、`cache-executor-worker-N`、`cache-send-worker-N`。

| 观测 | 结论 |
| --- | --- |
| cache 计数全 0、网络 pending 0、标志仍亮 | 简化后不应出现；若仍出现是别处的计数/显示问题 |
| `pre_write_count > 0`、`temp_live_count ≥ temp_slots` | B 的 temp 预算卡住 |
| `active_temp_op_count > 0` + `send_queue_depth/年龄` 增长 | B 的 worker 卡住/死亡 |
| 网络 `pending_request_count > 0` 且年龄持续增长 | C 丢响应 |

但复现可能持续很久、读写形态复杂，YDDR 的按需窗口容易只抓到尾巴，长期方案见下一节。

## 常驻探针（已定方向，未实现）

轻量环形缓冲，不只在 diag 期间开：

1. **每次 100 ms 轮询采一条**：复用现有 runtime watcher；用 `try_snapshot` 拿 cache/
   网络快照，拿不到锁就记 `skipped`，不阻塞 IO。
2. **字段**：target、单调时间戳、staging pending、resident 脏块 / temp live / pre-write /
   合计、active temp op、temp flush in-flight、exec/send 队列深度与最老年龄、网络 pending
   数与最老年龄/op/offset/length、会话状态、last_read/write_progress、各 worker 进度计数。
3. **环形缓冲**：默认保留 5–10 分钟（100 ms × 6000 = 6000 条，几百 KB），可调。
4. **变化记录**：脏块计数每次增/减额外记一条转移，能看到卡在哪个计数上，而不只是周期采样。
5. **自动转储**：busy 连续超过 30 s 且没有网络进展（pending 年龄在涨、或收发字节不变）时，
   把环形缓冲 + 完整快照写盘并打 `stuck` 标记，不用等用户手动 `diag stop`。
6. **worker 心跳**：scheduler / executor / send worker 各加只增计数（每轮 +1）和最后进展
   时间；队列非空但计数长时间不涨即可判定 worker 卡死/死亡。
7. **补充计数**：`pending_write_fragments` 最老记录年龄、commit 失败/重试次数、temp flush
   失败次数、最后一次成功 flush 时间，用来区分“没在刷”和“一直刷但失败”。
8. **导出**：`diag stop` 或单独命令导出 JSONL/CSV，和 YDDR 会话放一起；卡片 tooltip 可以
   直接显示这几个原始计数，方便报障。

## 实施清单（未开始）

1. cache 活动快照：只按 `dirty_block_count > 0`（resident + temp_live + pre_write）判 busy；
   去掉 `active_temp_op_count`；把三个分项单独暴露给诊断。
2. 客户端 `is_write_busy` 直接等于 `has_unflushed_writes`；删除 2 秒保持窗口；
   `last_write_activity_ms` 只留作诊断（单调时钟）。
3. UI 侧如需防闪，加 debounce / 最短显示时间，不把平滑放回后端。
4. 常驻环形缓冲 + 变化记录 + 自动转储 + worker 心跳 + 缺失计数。
5. 根据探针抓到的现场，再决定具体修复：提交失败重试/上限、`media.instance` 为空时延后、
   temp flush 退避/上限、数据面请求超时或 pending 年龄看门狗。

验收口径：

- 每次 100 ms 采样，badge 与 `has_unflushed_writes` 完全一致；最后一笔 flush 完成后
  的下一拍就应该变回不忙（UI 允许自己的最短显示时间）。
- 系统时间前后跳变不影响 badge。
- 卡住场景下能自动导出环形缓冲，并能从心跳/队列年龄直接判断是“没人干活”还是
  “有请求没回来”。
