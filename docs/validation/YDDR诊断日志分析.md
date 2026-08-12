# YDDR 诊断日志分析

本文面向维护人员，定义 YDDR session 的完整性检查、事件解释、wait/sync 聚合、开销基线和故障分析顺序。普通用户只需按 [tauri-client 诊断日志](../projects/tauri-client/diagnostics.md) 开始、复现、关闭并发送整个目录，不需要执行本文命令。

## 1. 分层与线程边界

YDDR 固定分为三层：

```text
宿主控制与产品语义
  -> DiagnosticSessionManager / ProductRecorder / incident / snapshot
  -> 固定容量 incident + critical + normal recorder
  -> 唯一 collector / SessionStore

同进程 yddr-winapi.dll
  -> IAT / 动态解析观测
  -> 固定容量 native ring
  -> 独立 native writer
  -> Rust recorder callback

ProcessObserver
  -> 独立低频 sampler
  -> 资源、模块与 recorder 自观测
```

业务线程上的 Rust 入口只做 generation 闸口、固定字段编码和非阻塞入队；原生 hook 只做 TLS/原子状态、必要的 pending correlation、可选栈采集和 native ring 入队。日志文件 I/O、字典去重和 summary 生成不在业务线程执行。ring、host recorder 或 session 容量不足时累计 dropped 状态，不把诊断失败返回成业务 I/O 失败。

## 2. Session 完整性

分析前先检查：

1. `manifest.json` 能解析，session ID、generation、schema 和所有事件文件一致。
2. `manifest.state` 为 `complete`，并存在内容正确的 `complete.marker`。
3. `summary.txt` 与 manifest 最终统计一致。
4. `events-*.bin` 和 `dictionary.bin` 没有 checksum 错误或截断尾。
5. provider 最终状态为 stopped，`normal_dropped_full`、`critical_dropped_full`、`incident_dropped_full`、`dropped_capacity`、`incident_dropped_capacity`、`dropped_collector_failed` 和字典容量状态均已读取。

缺少 `complete.marker`、manifest 仍为 `recording` 或尾部截断不代表目录无价值。读取器会保留已经完整写出的 chunk；分析结论必须明确标注 session incomplete，并避免把缺失的最终事件解释成“程序没有执行”。

## 3. 事件与关联

所有事件共用 session generation、单调时间、进程/线程 ID 和统一 envelope。主要 provider 为：

- Product：event、span、counter、state transition、incident 和 snapshot；
- WinAPI：network、file/device、wait/sync、thread/process、module/exception、memory/time 和 error；
- Process：资源样本、模块 load/unload 和 sampler 错误。

跨层分析以单调 ticks 为排序依据。operation/request/product-session、correlation、incident、stack 和 snapshot ID 用于关联；UTC 只用于人工对齐，不能拿会回拨的 wall clock 计算延迟。

pending/completion 必须成对理解：pending 表示提交已被系统接受但尚未终结，不是致命错误；completion 通过 overlapped/correlation ID 回到提交事件。997、996、10035 等值必须同时检查 API、flags、raw error、last error、WSA error 和后续 completion，不能脱离调用语义只按数字判定掉线。

`DeviceIoControl/NtDeviceIoControlFile` 的 `control_code=0x222402` 表示 YumeDisk 应用命令。带 `DEVICE_COMMAND` flag 时，`device_command` 保存 48 字节固定输入头偏移 4 的原始命令号：heartbeat=`6`、PostReadSlot=`20`、PostWriteSlot=`21`、ReadAck=`22`、WriteAckBatch=`23`、SubmitSlot=`24`、CancelSlot=`25`、PostEventSlot=`27`、SubmitEventSlot=`28`；未知命令保留原始数字。没有该 flag 表示输入不是目标 IOCTL、长度不足或指针不可安全读取，不能把 `device_command=0` 擅自解释为命令 0。submission 与已关联的 wait/IOCP completion 必须携带相同命令号。

## 4. 高频 wait/sync 与 readiness 聚合

普通快速 wait/sync、可证明正常的 readiness、完成查询和文件 I/O 事件采用固定容量聚合，避免驱动 I/O 洪峰在数分钟内耗尽默认 session：

- 普通范围为 wait/sync 域及 select、overlapped wait、IOCP wait 等预期阻塞 API；
- readiness 范围只包括 `recv/send` 成功或 WouldBlock、`WSAGetLastError` 的 10035/996/997、Mio `IOCTL_AFD_POLL` 提交/预期取消及其已关联 IOCP completion；
- `GetLastError` 的 `ERROR_SUCCESS`、`WSAEWOULDBLOCK`、`ERROR_IO_INCOMPLETE` 和
  `ERROR_IO_PENDING` 按正常同步/异步状态聚合，并保留首条及每 1024 次采样明细；其他
  非零错误始终保留明细；
- `GetOverlappedResult`、`GetQueuedCompletionStatus/Ex` 只聚合正常 completion，失败 completion 始终保留明细；
- 成功的 `PostQueuedCompletionStatus` 进入聚合，失败提交始终保留明细；
- `ReadFile/WriteFile`、Ex 变体和 `NtReadFile/NtWriteFile` 的正常成功、pending 和普通快速返回可聚合；终态失败、慢调用、显式要求保留和 incident 窗口事件仍保留明细；
- 达到两秒慢调用阈值的成功同步 `ReadFile/NtReadFile` 才检查句柄类型；char/pipe 读取标记 `EXPECTED`，不因正常等待输入启动 incident。普通快速磁盘读取不会额外调用 `GetFileType`，真实读取失败仍按错误处理；
- AFD poll 同步返回成功但仍投递 IOCP completion 时也会建立 correlation，不会形成两条孤立明细；
- 上述正常范围之外的终态失败、native status、250 ms 以上长尾、显式栈事件和 incident 窗口内事件一律保留完整明细；
- YumeDisk 数据命令按命令号建立独立固定桶，避免不同 slot/ack/submit/cancel 路径在同一 API 桶中混为一体；heartbeat `6`、未知命令和真实终态失败不进入数据命令聚合；
- `CancelIo`、`CancelIoEx` 和 `NtCancelIoFileEx` 会先关联 pending operation；只有已明确
  请求取消且后续 completion 返回 `STATUS_CANCELLED` 或 `ERROR_OPERATION_ABORTED` 时才标记
  `EXPECTED`。已关联的 Mio `IOCTL_AFD_POLL` 取消 completion 也固定视为 readiness 正常收束，
  因为取消请求可能跨越诊断 session 边界；其他未关联取消状态仍按真实失败保留；
- incident 起始、终态失败和慢调用始终保留完整明细与栈。每个 incident 的前 1024 条
  普通窗口事件保留完整明细，之后每 1024 条保留一条事故采样；其余高频正常事件回到
  普通聚合/记录路径，可继续按 QPC 窗口关联，但不消耗 incident reserve；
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

`SAMPLED` 明细已经包含在对应聚合的 `object` 计数中，统计总量时不能重复相加。异常退出最多可能失去最后一个尚未周期 flush 的聚合窗口；此时 session 本身也会明确为 incomplete，已写出的样本、长尾、错误和事故事件仍可使用。

### 4.1 事件容量分区

默认 512 MiB session 事件空间按唯一闸口分为三段：normal 区、16 MiB incident reserve 和 2 MiB finalization reserve。normal 与普通 critical 共用 normal 区；只有 envelope 中 `incident_id != 0` 的事故边界、窗口事件、snapshot、summary 及其栈字典进入独立 incident 通道。session-final snapshot、coverage 最终收束、停止状态和 complete 所需事件只使用 finalization reserve。

普通区耗尽时，manifest/summary 中 `event_capacity_reached=true`，并保留 `event_capacity_reached` core marker；后续非事故事件计入 `dropped_capacity`，但晚发生事故仍可写入。incident reserve 耗尽时，`incident_capacity_reached=true`，并保留 `incident_capacity_reached` core marker；拒绝量进入 `incident_dropped_capacity`，finalization reserve 仍可完成 session。`incident_enqueued`、`incident_dropped_full` 和 `incident_max_depth` 用于判断事故专用通道是否发生瞬时反压。

容量判断不能只看 `EventPriority::Critical`：普通 critical 不得借用 incident reserve，事故窗口内即使优先级为 normal，只要已有非零 incident ID 就必须进入事故区。离线分析应先检查两类 capacity marker 和各自 dropped 统计，再判断事故链缺失是“未发生”还是“对应独立容量已耗尽”。

## 5. 内部解析工具

从仓库根目录执行：

```powershell
cargo run --manifest-path windows/yddr/Cargo.toml --example session-inspect -- <session-directory>
cargo run --manifest-path windows/yddr/Cargo.toml --example session-inspect -- <session-directory> --coverage-details
cargo run --manifest-path windows/yddr/Cargo.toml --example session-inspect -- <session-directory> --winapi-details
```

第一条输出摘要；只有 coverage 存在 unknown/failed 或需要审计明确排除项时才使用第二条。需要定位日志洪水、聚合缺口、某一 API 的 stored/represented 比例或按 YumeDisk 命令区分设备调用时使用第三条；其 `winapi_volume` 同时输出 `command_present` 与 `device_command`，避免正常分析被逐 API 数据淹没。

工具会只读输出：

- session complete、generation、事件/字典数和截断状态；
- process resource 最小/最大值、模块 load/unload 和 sampler 错误；
- incident、snapshot、summary 和 unavailable/failed/budget 状态；
- WinAPI 实际记录数、aggregate 数、聚合代表的调用总量、样本数和各结果类别；
- 模块 identity、raw stack 到 module/RVA 的映射率及符号化问题；
- import/dynamic WinAPI coverage 的 hooked/excluded/unknown/failed 分类。

解析工具不修改 session。若需要其他统计，应在 `windows/yddr/examples/session-inspect.rs` 或正式 store API 上增加只读解码，不使用脚本猜测二进制布局。

## 6. 故障分析顺序

统一按以下顺序分析，避免先从单条错误跳到结论：

1. **完整性**：确认 complete/incomplete、truncated、capacity 和 dropped；先界定证据缺口。
2. **覆盖率**：检查当前产品模块的 WinAPI coverage；存在 unknown/failed 时先确认目标调用是否根本未被观测。
3. **事故窗口**：按 incident ID 找触发、开始/结束 snapshot 和 `IncidentSummary`，确认多层错误是否属于同一事故。
4. **系统调用链**：按 thread、operation/correlation 和 QPC 还原提交、pending、readiness/wait、completion、错误返回和 close。
5. **应用决策链**：关联产品 span、session/transport 状态、AppKernel broken、cache failure 和 terminal drop decision，区分“系统返回错误”与“应用把错误判成致命”。
6. **资源与调度**：对齐 process sample、queue depth、最老 pending、线程/handle、working set/private/commit 和 recorder 自身积压，检查饥饿、长尾或日志反压。
7. **调用栈**：先使用 raw module/RVA；有匹配 PDB 时再离线符号化。缺少符号不能抹掉 raw address，也不能把第三方模块地址误认成产品函数。

针对 997，必须找到错误从具体 Windows API 返回的事件、同一 operation 的后续 completion/重试、Rust/应用层收到的映射结果，以及最终 session/transport/drop 决策。只有“日志里出现 997”不足以证明 997 本身导致 TCP 关闭。

## 7. 开销验收方法

固定 probe 同时执行 loopback TCP echo、文件写入/同步/读取和 payload 一致性校验，并输出 wall time、吞吐、网络/文件 p50/p95/p99/max、进程 CPU、working set/private bytes、事件量和所有 dropped counter。

```powershell
cargo build --manifest-path windows/yddr/Cargo.toml --example overhead-probe --release
.\windows\yddr\target\release\examples\overhead-probe.exe disabled <yddr-winapi.dll> 16384
.\windows\yddr\target\release\examples\overhead-probe.exe enabled  <yddr-winapi.dll> 16384
```

两种模式都加载同一 DLL并安装同一 manager；disabled 不执行 start，enabled 才启动 provider 和 session。每次运行使用独立进程，至少交替重复 5 轮并比较中位数和范围，不能拿单次冷启动结果作结论。disabled 必须满足 `recorder_present=false`、`session_present=false`、`events=0`、所有 dropped 为 0；enabled 必须生成一个完整 session、payload 结果不变且所有队列错误可见。

该 probe 是 4 KiB 高频系统调用微基准，用于放大 observer 固定成本，不等同于 64 KiB 网络帧、12 Mbps 公网或真实文件资源管理器负载。发布验收还必须在 `vm_win11` 和目标用户机执行真实 start/stop、挂盘和读写场景。

## 8. 用户机回传检查

收到用户目录后至少保留：

- 完整 session 文件夹；
- `tauri-client.exe` SHA-256、文件大小和版本来源；
- 复现的大致本地时间、是否看到 Windows 盘消失、Tauri 显示状态以及用户点击关闭日志是否成功；
- 若没有掉盘，也要保留一次正常关闭的 session，用于确认 coverage、栈、资源、关联和停止收束是否到位。

日志不包含业务 payload 和认证材料，但仍按内部诊断材料保存。对外共享前遵守 [tauri-client 诊断日志](../projects/tauri-client/diagnostics.md) 的隐私边界。
