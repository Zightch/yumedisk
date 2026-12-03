# orchestration

## 定位

`orchestration` 位于 `cache/src/cache/orchestration/`，是当前 cache 的编排层。

它把前台读写请求收成固定四步：

1. 旁路判断
2. 裁决
3. 排队 / 提交
4. 等待与重判

真正的同步重 I/O 大多下沉到 execution / worker；例外是 large read 旁路和多块缺失的
span 读，它们在调用线程同步执行，但仍走 execution 的统一执行口。

## 目录组成

- `planning.rs`
  - 锁内动作选择、resident admission、flush 提交策略
- `foreground.rs`
  - 前台循环、flush 提交、等待、reply 接收和重判
- `transitions.rs`
  - completion 的统一提交口
- `jobs.rs`
  - exec / send 队列和 job reply 通道
- `worker/`
  - 后台运行时，见 [worker.md](./worker.md)

## 旁路判断

读入口先判断 large read 旁路：

```text
large_read_bypass_bytes > 0
and length >= 阈值
and 请求范围不与下列任意一项重叠：
  - resident 脏块 / LoadingRemote
  - flush pending / inflight
    -> 直接 right.read_at，不查 resident、不插入、不触发 readahead
```

写入口先判断 large write 旁路：

```text
large_write_bypass_bytes > 0
and length >= 阈值
and 请求范围不覆盖 resident
    -> flush.submit(offset, data, Immediate)，不产生 resident 状态
```

两条旁路都不做“部分 direct、部分 cache”的混合拼接：
只要与左侧数据重叠，整笔请求回普通 cache 路径。

## 连续读 readahead

readahead 只在单块缺失的远端读路径触发：

- 连续读按 `block → 4×block → configured` 爬坡：第一次只取当前块，第二次放大到
  `4×block`，第三次起用满 `readahead_bytes` 上限；默认 `4 KiB → 16 KiB → 32 KiB`，
  `configured` 上限 `64 KiB`（默认值表见 [运行约束](./runtime-constraints.md)）
- 一次 `right.read_at` 从块起点拉整个窗口
- 任何一次不连续的远端读都会把爬坡清零，回到单块读；命中不经过爬坡计数
- 请求块安装进 resident，后续完整块通过 `try_insert_ready` 机会性插入 FIFO
- FIFO 没有空位时只保留请求块，不驱逐其他块
- 窗口读越界时回退为单块读
- 多块缺失走 span 整段读时不触发 readahead；不连续的随机/stride 读不会继续爬坡

跨块请求如果只有一个缺失块，仍可能由逐块路径触发 readahead；只要进入 span 路径，
预取窗口就不参与。

## 动作词汇

读动作：

- `Copied`
- `LoadRemote { read_len }`
- `LoadFlush`
- `FlushDirtyVictim`
- `Wait`

写动作：

- `Patched`
- `SubmitFlush { block_base, range, policy }`
- `Wait`

等待原因：

- `BlockLocal`
- `ResidentAdmission`

## 读路径

1. `read_locked()` 先做 large read 旁路判断。
2. `touched_blocks()` 得出本次请求覆盖的块。
3. 如果 touched blocks 不少于两个，且至少两个块在 resident 和 flush 都缺失、
   没有块处于 `LoadingRemote`，走 span 整段读：
   - 取最低缺失块起点到最高缺失块终点，由调用线程同步执行一次远端读；
   - 发起前记录 `mutation_epoch`，返回后比对；期间发生过本地写提交或写回 ack/回退
     时，不用这次远端数据安装，交给逐块路径重新裁决；
   - 已 Ready 的块直接 copy；
   - 被 flush 覆盖的块用 `overlay_block` 生成权威视图，不安装 resident；
   - 其余缺失块 best-effort `try_insert_ready`，FIFO 满就只返回、不缓存。
4. 不适用 span 时逐块裁决：
   - resident ready 直接 copy；`LoadingRemote` 等待；
   - flush 覆盖该块时走 `LoadFlush`：锁内 overlay pending/inflight，缺口合并成一次
     远端读；返回块视图但不安装 resident、不记录 hit；
   - 都没有才插入 `LoadingRemote` placeholder 并读远端；读取成功由
     `finish_remote_load_success` 照常安装，失败会撤销占位块，后续读可以重试。
5. readahead 只在单块缺失的远端读路径触发，span 路径不推进预取爬坡。

span 是唯一因 epoch 变化而放弃本次远端结果的读路径；单块主块照常安装，只有 readahead
附带块在 epoch 变化时不安装。

## 写路径

1. `write_locked()` 先做 large write 旁路判断。
2. resident ready 直接 patch 并记录 dirty range。
3. resident `LoadingRemote`：等待 `RemoteLoadInProgress`，不在块上挂 patch。
4. resident miss：不读远端、不做 RMW，把本次写的实际字节范围直接提交 flush；
   与同块已有的 pending 范围合并。
   - 覆盖整块 -> `Immediate`
   - 局部写 -> `Hold { flush_merge_ttl }`
5. 提交前等 inflight 重叠解除和 pending 容量。等待会释放 state 锁，期间同一块可能
   被读线程装进 resident，所以唤醒后必须复查：
   - 块已 Ready -> 回到 planning 走 patch；
   - 块是 `LoadingRemote` -> 继续等待加载完成；
   - 仍然缺失 -> 才提交 flush。
6. large write 旁路同样在等待容量后复查覆盖范围：等待期间出现 resident 块就放弃
   旁路，改走逐块路径，避免留下旧 clean 页。
7. flush 覆盖该块时不再拼块安装 resident：新写的字节只是并进 pending，
   读时由 flush 统一补缺口。
8. 写调用返回即表示“本地已接受”，远端写入是异步的。

## flush 提交

- resident dirty victim 被选中时，先把它所有 dirty ranges 提交 flush，再清 dirty、再淘汰。
  提交等待期间同块的新写不会被清掉：唤醒后重新取最新脏范围再提交、再清。
- 提交前检查 inflight 重叠；重叠时释放 state 锁等待 `state_changed`，ack 后继续。
- 再检查 pending 字节容量；超过 `flush_pending_limit_bytes` 时登记容量等待者、唤醒
  scheduler 派发最老范围，并等待容量释放。
- 提交成功后通知 scheduler；写调用本身只保证“本地已接受”。

## 数据链

- action 是决策结果
- job / flush 提交是执行载体
- transition 是完成提交口
- 前台除 large read 旁路和多块 span 读外，不直接执行 right I/O

## 控制链

1. 前台锁住 state。
2. planning 做当前块的一次性裁决。
3. 命中快路径立即返回。
4. 等待原因挂到 `block_local_changed` / `resident_admission_changed`。
5. 单块远端读 enqueue job 并等待 reply；large read 旁路和 span 读在调用线程直接执行。
6. flush 提交可能阻塞在 `state_changed` 上等待 inflight ack 或 pending 容量释放；
   唤醒后重新复查 resident 再裁决。
7. reply / ack 返回后重新锁内重判。

## 阻塞链

块级：

- `RemoteLoadInProgress`

resident admission：

- `VictimNotReady`

flush：

- 与 inflight 重叠的提交直接等待 ack，不产生新的 `WaitReason`
- pending 字节超过上限时同样直接等待容量，不产生新的 `WaitReason`
- 失败范围由 flush 按 `retry_at` 退避，前台不会因失败范围立即回到同一提交

当前前台阻塞规则：

- resident hit 不因为无关 miss 被全局拖住
- large I/O 旁路不改变 cache 容量，也不触发淘汰

## 职责范围

- 不直接做 touched 计算
- 自身不发起 right I/O；large read 旁路和多块 span 读由 cache 入口在调用线程调用
  execution 执行
- 不接管底层块表
- 不在 completion 路径散装改多层状态

执行与后台运行时细节分别见：

- [execution.md](./execution.md)
- [worker.md](./worker.md)
