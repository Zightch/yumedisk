# 容量与聚合

YDDR 对高频 wait/sync、readiness 和文件 I/O 采用固定容量聚合，避免驱动 I/O 洪峰在数分钟内耗尽默认 session。

## 1. 高频 wait/sync 与 readiness 聚合

普通快速 wait/sync、可证明正常的 readiness、完成查询和文件 I/O 事件采用固定容量聚合：

- 普通范围为 wait/sync 域及 select、overlapped wait、IOCP wait 等预期阻塞 API；
- readiness 范围只包括 `recv/send` 成功或 WouldBlock、`WSAGetLastError` 的 10035/996/997、Mio `IOCTL_AFD_POLL` 提交/预期取消及其已关联 IOCP completion；
- `GetLastError` 的 `ERROR_SUCCESS`、`WSAEWOULDBLOCK`、`ERROR_IO_INCOMPLETE` 和 `ERROR_IO_PENDING` 按正常同步/异步状态聚合，并保留首条及每 1024 次采样明细；其他非零错误始终保留明细；
- `GetOverlappedResult`、`GetQueuedCompletionStatus/Ex` 只聚合正常 completion，失败 completion 始终保留明细；
- 成功的 `PostQueuedCompletionStatus` 进入聚合，失败提交始终保留明细；
- `ReadFile/WriteFile`、Ex 变体和 `NtReadFile/NtWriteFile` 的正常成功、pending 和普通快速返回可聚合；终态失败、慢调用、显式要求保留和 incident 窗口事件仍保留明细；
- 达到两秒慢调用阈值的成功同步 `ReadFile/NtReadFile` 才检查句柄类型；char/pipe 读取标记 `EXPECTED`，不因正常等待输入启动 incident。普通快速磁盘读取不会额外调用 `GetFileType`，读取失败仍按错误处理；
- AFD poll 同步返回成功但仍投递 IOCP completion 时也会建立 correlation，不会形成两条孤立明细；
- 上述正常范围之外的终态失败、native status、250 ms 以上长尾、显式栈事件和 incident 窗口内事件一律保留明细；
- YumeDisk 数据命令按命令号建立独立固定桶，避免不同 batch/ack/event 路径在同一 API 桶中混为一体；heartbeat `6`、未知命令和终态失败不进入数据命令聚合；
- `CancelIo`、`CancelIoEx` 和 `NtCancelIoFileEx` 会先关联 pending operation；只有已请求取消且后续 completion 返回 `STATUS_CANCELLED` 或 `ERROR_OPERATION_ABORTED` 时才标记 `EXPECTED`。已关联的 Mio `IOCTL_AFD_POLL` 取消 completion 也固定视为 readiness 正常完成，因为取消请求可能跨越诊断 session 分界；其他未关联取消状态仍按失败保留；
- incident 起始、终态失败和慢调用始终保留明细与栈。每个 incident 的前 1024 条普通窗口事件保留明细，之后每 1024 条保留一条事故采样；其余高频正常事件回到普通聚合/记录路径，可继续按 QPC 窗口关联，但不消耗 incident reserve；
- 聚合锁只使用 `TryAcquireSRWLockExclusive`；业务 hook 竞争失败时进入同桶固定原子旁路计数，不等待聚合器，也不放大全量日志；
- 每个 API/结果类别/设备命令类别的第 1 次及后续每 1024 次保留一条带 `SAMPLED` flag 的明细；
- 独立 scanner 约每秒输出聚合，stop 在 hook 排空后输出残余聚合并再次排空 writer。

带 `AGGREGATE` flag 的 WinAPI runtime 事件字段固定解释为：

| 字段 | 含义 |
| --- | --- |
| `api` / `domain` | 被聚合的原始 API 和领域 |
| `qpc_begin` / `qpc_end` | 本桶首个开始和最后完成时间 |
| `object` | 本聚合代表的精确调用数 |
| `auxiliary` | 所有调用耗时 ticks 的饱和求和 |
| `result_code` | 单次最大耗时 ticks |
| `requested_bytes` / `completed_bytes` | 本窗口请求/完成字节的饱和求和 |
| `control_code` | `0=success`、`1=timeout`、`2=abandoned`、`3=alerted`、`4=would-block`、`5=pending`、`6=expected` |
| `device_command` / `DEVICE_COMMAND` | 数据命令聚合桶保留对应命令号和 flag；非设备命令聚合不设置该 flag |
| `thread_id` | 固定为 0，表示跨线程汇总 |

`SAMPLED` 明细已经包含在对应聚合的 `object` 计数中，统计总量时不能重复相加。异常退出最多可能失去最后一个尚未周期 flush 的聚合窗口；此时 session 本身也会标记为 incomplete，已写出的样本、长尾、错误和事故事件仍可使用。

## 2. 事件容量分区

默认单 session 的事件容量上限为 512 MiB，字典容量上限为 64 MiB。事件空间按固定划分分为三段：normal 区、16 MiB incident reserve 和 2 MiB finalization reserve。normal 与普通 critical 共用 normal 区；只有 envelope 中 `incident_id != 0` 的事故起止、窗口事件、snapshot、summary 及其栈字典进入独立 incident 通道。session-final snapshot、coverage 最终完成、停止状态和 complete 所需事件只使用 finalization reserve。

普通区耗尽时，manifest/summary 中 `event_capacity_reached=true`，并保留 `event_capacity_reached` core marker；后续非事故事件计入 `dropped_capacity`，但晚发生事故仍可写入。incident reserve 耗尽时，`incident_capacity_reached=true`，并保留 `incident_capacity_reached` core marker；拒绝量进入 `incident_dropped_capacity`，finalization reserve 仍可完成 session。`incident_enqueued`、`incident_dropped_full` 和 `incident_max_depth` 用于判断事故专用通道是否发生瞬时反压。

容量判断不能只看 `EventPriority::Critical`：普通 critical 不得借用 incident reserve，事故窗口内即使优先级为 normal，只要已有非零 incident ID 就必须进入事故区。离线分析应先检查两类 capacity marker 和各自 dropped 统计，再判断事故链缺失是“未发生”还是“对应独立容量已耗尽”。

普通区或事故区达到各自容量后只停止接收对应内容并累计独立 dropped/capacity 状态，不会互相挤占，也不会无限占满磁盘。应用不会自动上传日志，也不会自动删除旧 session；问题确认结束后可由用户删除不再需要的旧目录。

## snapshot 队列与源分片保留

- snapshot 队列深度为 16；默认 incident 窗口为 60 秒。两者都比早期版本扩大，以减少事故现场因队列满或窗口过短被截断。
- snapshot 是异步拷贝。只要还有 snapshot job 在队列中或正在拷贝，normal 事件的 `evict_expired` / `evict_for_capacity` 暂停，保留窗口可以临时超过普通预算，最多允许一个 `snapshot_max_bytes` 的额外占用；数据完整性优先于软保留上限。
- 源分片在拷贝完成前不会被淘汰；代价是窗口可能短暂超出资源上限，期间新事件仍受 session 容量检查，可能触发 `event_capacity_reached`。
- 队列满时不阻塞事件流水线，记 `snapshot_skipped` 并继续；拷贝失败记 `snapshot_failed`。`snapshot_skipped/completed/failed` 写入 session manifest 和 summary，不再没有出口。
