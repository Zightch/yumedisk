# 运行时与 provider

YDDR 的 session 生命周期、provider、incident、snapshot、sampler 和覆盖率规则。宿主命令差异见 [rust-cli README](../rust-cli/README.md) 和 [tauri-client 诊断日志](../tauri-client/diagnostics.md)。

## 1. Provider 生命周期

- 每次 session 的 provider 顺序固定为 `incident -> process -> winapi`；停止时反向先关闭 WinAPI hook，再由 process provider 写入最终资源样本，最后由 incident provider 写事故结束、session final snapshot 和 summary。
- WinAPI observer 由同进程 `yddr-winapi.dll` 提供。宿主只接受自身目录或版本化资源中精确命名的 DLL，不搜索环境变量、工作目录或系统 DLL 路径。
- DLL 存在且 ABI 匹配时按需加载 WinAPI provider，同一进程后续 session 复用已初始化 observer；DLL 不存在时 WinAPI provider 状态为 `unavailable`，但 Rust recorder session 仍正常启动、停止并生成 complete manifest。
- DLL 存在但损坏、缺少导出或 ABI 不兼容时，start 直接失败，不按“缺失 DLL”降级。
- provider 停止时把当前产品模块的 WinAPI import、动态符号解析及 hooked/excluded/unknown/failed 分类写入 session；这些最终覆盖元数据使用独立保留区，即使普通事件已达到 session 容量上限也不能令正常 stop 失败。
- 重复 start/stop 为幂等操作；进程退出时若诊断仍在运行，会在生命周期超时内执行 stop、排空并完成 session。
- process sampler 使用条件变量接收停止通知，不依赖采样周期自然到期；start 等待首个样本 ready，stop 受统一 deadline 约束且不执行无界 `join`。若 worker 未在期限内退出，仍保留其所有权，后续 stop 可继续重试，不能启动下一代 session 覆盖现场。

## 2. Incident 与 snapshot

- YDDR 只维护一个进程级 incident coordinator。产品错误、超过 2 秒的非预期慢调用、WinAPI 调用失败、transport/session 失效、cache 失败和掉盘决策都会进入同一条 5 秒事故窗口；窗口内后续触发复用主 incident ID，不再由各组件分别分配互不关联的事故号。
- incident 的开始快照、窗口结束快照和 session final 快照由独立的 `yumedisk-diagnostic-incident` worker 异步采集。每个 provider 回调预算为 10ms，只允许有界 `try_lock` 和数字转换；拿不到状态时写 `unavailable`，回调失败、超预算和落盘拒绝都有独立标志与计数。
- 每个事故结束时写 `IncidentSummary`，汇总触发数、产品/WinAPI/process 事件数、snapshot requested/captured/unavailable/failed/dropped 和结束原因。
- incident 窗口内的事件按 [容量与聚合](./capacity.md) 的分区规则写入 incident reserve，不与普通事件互相挪用。
- transport 断开会在 connection 状态销毁前先提交一份 inline 快照；网络 I/O、remote session close、AppKernel broken、cache failure 和 terminal drop 决策也会写产品触发。若 WinAPI 已经开启事故窗口，这些触发会直接加入同一个 incident。

## 3. Process sampler

- process provider 只使用一个名为 `yumedisk-diagnostic-process-sampler` 的低频线程：默认每 2 秒采集进程资源、每 5 秒核对模块，只有达到变化阈值、30 秒 heartbeat、初始样本或最终样本时才写事件。
- 资源样本包含 working set、private/commit、虚拟地址 reserve/commit/private/mapped/image、page fault、handle/thread/heap、进程 I/O counters，以及 recorder 队列深度、batch、落盘字节、分片数、容量状态和丢弃量；allocation 指标由业务按需调用协作式采样接口累计，不 hook 或全量记录每次分配。
- 首版线程观测方式固定为 `EVENT_STACKS_ONLY`：不使用 `SuspendThread`、PSS 或默认 ETW sampled profile，不为周期采样暂停业务、loader 或 heap 线程；产品运行时会为非零结果、incident、abandoned span、超过 250ms 的 span 和显式 `instant_with_stack` 捕获当前事件线程栈。
- process provider 记录模块 load/unload、base/size、路径 SHA-256、build ID 和 PDB GUID/age；日志只公开 image/PDB basename，不写模块完整路径。session 级 stack/string/module dictionary 共用同一 ID 空间，冲突会令 session 失败。
- 离线 `StackReport` 会合并 process 周期模块事件与 WinAPI 即时 module load/unload，按时间区间处理 unload 和 base reuse，并把 raw address 解析为 module/base/RVA；可注入符号解析器，缺少符号时仍保留 raw/module/RVA。

## 4. 观测范围与记录语义

- 产品侧只注册中立数字快照：BackendRust、网络挂载表、`network-core` session/connection/transport、cache 和 AppKernel 会话与响应队列等；快照不保存服务器地址、disk ID、路径、payload、领盘码或 secret。
- 997 pending、996 incomplete、10035 WouldBlock 和仅处于 incident 上下文的事件不占用 critical 队列；预期会阻塞的 wait/sleep/select/IOCP wait 即使耗时较长也只保留时序和栈，不自动开启慢调用事故；事故起点和终态失败仍使用 critical 保留通道。
- `diag status` 输出 session、provider、recorder、incident coordinator、sidecar 和原生 observer 状态，包括事故主 ID、触发合并数、snapshot 结果、summary、队列丢弃、ring、pending、在途 hook、WinAPI coverage 分类和错误字段。
- `diag_process` 行单独输出 sampler 生命周期、采集/写入/未变化计数、资源和模块失败、load/unload 与当前活动模块数。
- 诊断生命周期不持有宿主业务互斥锁。停止和日志结束期间，磁盘事件、网络响应、session notice 和掉盘回收链不会因为 shell 命令分发锁而被暂停。
- 进程退出时 tauri-client 先执行网络 shutdown，再停止 YDDR 并完成 final snapshot；这是当前产品取舍。最终快照里网络现场可能已经退化为 unavailable，不能把它当成完整网络现场。rust-cli 仍在停止 YDDR 之后才关闭 Backend/network。

## 5. 诊断挂起点（hold）保留规则

`windows/yddr/src/hold.rs` 提供 `yddr::hold(point)`：首次调用时读取并缓存 `YDDR_HOLD_POINT`、`YDDR_HOLD_MS`、`YDDR_HOLD_COUNT`，点名字匹配配置值时在当前线程睡眠指定毫秒数，达到次数上限后不再睡眠；未配置或名字不匹配时只做一次静态判断就返回。

- `yddr::hold` 是待命诊断能力。复现提交积压、弹出与在途写交错、慢链路重连这类时序问题时，在候选路径插入一个调用点就能制造停顿，不改构建配置，也不引入依赖。
- 全仓零调用是预期状态：调用点在联调结束后随临时探针一起拆除，能力本身留在框架里。后续审计不得按 0 引用删除 `hold.rs` 或 `lib.rs` 的 `hold`/`hold_enabled` 导出；确需删除时，在计划里单独论证，并写明替代的时序注入手段。
- 新增调用点按诊断框架规则评审：放在可拆除的诊断位置；不设置环境变量时行为与未插入调用点时一致；不记录 payload、路径、disk ID 或认证材料；不把挂起结果返回成业务错误；落在业务线程上的调用点要写明挂起窗口和背压影响，联调结束后拆除。

## 6. 预算诊断（BudgetProbe）

`yddr::register_budget_probe` 是给“本应在预算内完成”的等待用的通用诊断能力：

- 组件注册一个稳定名字、预算时长和一个非阻塞 probe；probe 返回当前阶段、已等待时长和最多四个数字计数；
- 只有诊断 session 活动时，process sampler 才在原有 tick 里检查注册表；YDDR 关闭时只有一次原子读，不调用 probe；
- probe 超过预算时，按“每次等待窗口只报一次”调用注册时给的 `on_expired` 回调；调用方在回调里用现有 product recorder/incident 记录 `BUDGET_EXCEEDED`，YDDR 不另建事故系统；
- probe 和回调都必须有界、非阻塞，不得获取可能挂住的业务锁；probe panic 被框架捕获，不影响 sampler；
- 这是诊断能力，不改变业务等待、取消或恢复语义。恢复仍由调用方按原有所有权规则处理。
