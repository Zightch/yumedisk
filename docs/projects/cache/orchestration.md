# orchestration

## 定位

`orchestration` 位于 `cache/src/cache/orchestration/`，是当前 cache 的编排层。

它把前台读写请求收成固定四步：

1. 旁路判断
2. 裁决
3. 排队 / 提交
4. 等待与重判

真正的同步重 I/O 不在 orchestration 内直接执行。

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
  - resident 脏块 / loading / pending patch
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

readahead 只用于 `length <= block_size`、从块起点开始、且 `offset == last_read_end`
的连续读：

- 默认 `readahead_bytes = 32 KiB`，上限 `64 KiB`
- 一次 `right.read_at` 从块起点拉整个窗口
- 请求块安装进 resident，后续完整块通过 `try_insert_ready` 机会性插入 FIFO
- FIFO 没有空位时只保留请求块，不驱逐其他块
- 窗口读越界时回退为单块读

单块随机读、跨块读和 stride 读不触发 readahead。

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
2. `touched_blocks()` 逐块处理。
3. 每个块按 `resident -> flush -> remote` 顺序裁决。
4. resident ready 直接 copy；loading 等待。
5. flush 覆盖该块时走 `LoadFlush`：锁内 overlay pending/inflight，缺口合并成一次远端读；
   返回块视图但不安装 resident、不记录 hit。
6. 都没有才插入 loading placeholder 并读远端；远端读失败会撤销占位块，后续读可以重试。

## 写路径

1. `write_locked()` 先做 large write 旁路判断。
2. resident ready 直接 patch 并记录 dirty range。
3. resident miss：不读远端、不做 RMW，把本次写的实际字节范围直接提交 flush；
   与同块已有的 pending 范围合并。
   - 覆盖整块 -> `Immediate`
   - 局部写 -> `Hold { flush_merge_ttl }`
4. flush 覆盖该块时不再拼块安装 resident：新写的字节只是并进 pending，
   读时由 flush 统一补缺口。
5. 写调用返回即表示“本地已接受”，远端写入是异步的。

## flush 提交

- resident dirty victim 被选中时，先把它所有 dirty ranges 提交 flush，再清 dirty、再淘汰。
- 提交前检查 inflight 重叠；重叠时释放 state 锁等待 `state_changed`，ack 后继续。
- 再检查 pending 字节容量；超过 `flush_pending_limit_bytes` 时唤醒 scheduler
  派发最老范围，并等待容量释放。
- 提交成功后通知 scheduler；写调用本身只保证“本地已接受”。

## 数据链

- action 是决策结果
- job / flush 提交是执行载体
- transition 是完成提交口
- 前台不直接执行 right I/O

## 控制链

1. 前台锁住 state。
2. planning 做当前块的一次性裁决。
3. 命中快路径立即返回。
4. 等待原因挂到 `block_local_changed` / `resident_admission_changed`。
5. 需要重 I/O 时 enqueue job 并等待 reply。
6. flush 提交可能阻塞在 `state_changed` 上等待 inflight ack 或 pending 容量释放。
7. reply / ack 返回后重新锁内重判。

## 阻塞链

块级：

- `RemoteLoadInProgress`

resident admission：

- `VictimNotReady`
- `VictimHasPendingPatches`

flush：

- 与 inflight 重叠的提交直接等待 ack，不产生新的 `WaitReason`
- pending 字节超过上限时同样直接等待容量，不产生新的 `WaitReason`

当前前台阻塞规则：

- resident hit 不因为无关 miss 被全局拖住
- large I/O 旁路不改变 cache 容量，也不触发淘汰

## 职责范围

- 不直接做 touched 计算
- 不直接执行 right I/O
- 不接管底层块表
- 不在 completion 路径散装改多层状态

执行与后台运行时细节分别见：

- [execution.md](./execution.md)
- [worker.md](./worker.md)
