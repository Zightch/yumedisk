# TODO：tauri-client 产品级通用诊断记录器框架

> 状态：当前活跃 TODO。
>
> 当前范围：`tauri-client` 已完成内嵌 `yddr-winapi.dll`、启动时 hash 部署、自动加载和停止态 manager 安装；下一步只在关键业务路径接入产品事件、关联和现场快照。设置界面动态开关、真实 session 生成和用户机联测继续留在后续步骤。本轮不改 KMDF/SCSI 驱动，不开启远端 server 诊断。
>
> 进度归档：已完成事实统一写入 [docs/progress/README.md](../progress/README.md) 所指向的当日进度文档；本文只保留当前目标、现状、未完成工作和开发约束。

## 1. 目标要求

### 1.1 产品定位

本轮目标不是再为某一次掉盘、某一个网络错误或某一段临时代码增加专用日志，而是在 `tauri-client` 内建立一套长期存在、可由普通用户直接操作的产品级通用诊断记录器。

记录器必须在后续业务逻辑、网络实现、缓存实现和线程组织发生变化后仍然保有基础诊断价值。即使某一段业务代码没有新增专用 trace，记录器也应继续提供：

- 统一单调时间轴以及进程、线程、模块和诊断 session 生命周期；
- 产品进程跨入 Windows API 边界时的调用、返回、耗时、错误和用户态调用栈；
- 文件、设备、网络、等待、线程、同步、定时、内存和进程生命周期等通用系统行为；
- 工作集、private bytes、commit、虚拟地址空间、句柄、线程、进程 I/O 和已支持 heap 指标的变化；
- 异常、进程退出、连接断开、session 失效、watchdog/drop 等事故标记前后的连续现场；
- 日志自身的队列深度、落盘进度、丢失事件、文件轮换和停止收束状态。

通用性采用三层结构实现：

1. **基础观测层**：Windows API、模块、线程、异常、时钟和进程资源采样，不依赖当前业务对象和函数名称。
2. **产品运行时层**：提供稳定的 event、span、counter、state transition、incident 和 snapshot 记录入口，用于表达请求、队列、等待、I/O 和错误决策等长期不变的运行时概念。
3. **问题增强层**：当某一模块出现新问题时，只在少量关键边界补事件字段或 snapshot provider，不重新实现 session、日志线程、文件格式、调用栈、内存采样和 UI 控制。

基础观测层必须能够独立工作；产品运行时事件用于增加业务语义，但不能成为记录器唯一的信息来源。

诊断项目固定落在：

```text
windows/yddr/
```

项目名固定为 `yddr`，全称为 `YumeDisk Diagnostic Recorder`。Rust 诊断核心、事件 schema、session/store、WinAPI observer 原生工程、probe 和解析测试都从该目录向下组织；`rust-cli`、`tauri-client`、`network-core` 等消费者只依赖 `yddr` 暴露的窄接口，不各自复制 recorder。

### 1.2 用户操作和 session 生命周期

设置界面增加明确的诊断区域，当前只提供一套正式运行模式，不提前暴露多档配置：

- 未运行时显示“开始生成日志”；
- 运行时显示“关闭生成日志”；
- 显示当前状态、开始时间和日志目录；
- Starting、Stopping 期间按钮禁用，防止重复启动或重复停止；
- 启动失败必须在界面显示可理解的错误，不能静默退化为“看起来正在记录”；
- 应用正常退出时必须走有界停止流程；异常退出留下未完成标记，不能伪装成完整日志。

进程内只允许一个活动诊断 session。生命周期固定为：

```text
Stopped -> Starting -> Running -> Stopping -> Stopped
                  \-> Failed <-/
```

唯一 `DiagnosticSessionManager` 持有当前状态、session generation、目录、provider 状态和停止收束。前端只读取该状态并发送 start/stop 命令，不复制维护另一份运行事实。

日志根目录固定为当前用户家目录：

```text
~/.yumedisk/log/
```

每次开始生成日志时创建独立时间目录，例如：

```text
~/.yumedisk/log/20260803-225742-<session-id>/
```

目录名同时包含本地时间和不会重复的 session ID。目录创建、路径规范化、权限和容量检查统一由后端完成，前端不得自行拼接真实路径。

### 1.3 动态启停必须覆盖既有运行对象

点击开始时，已经存在的磁盘、网络连接、缓存、后台 worker 和业务对象不能被要求重建。记录器需要提供进程级 `DiagnosticHub`：

- 未启用时，调用入口只进行极低成本的 disabled 判断；
- 开始时原子切换到新的活动 session；
- 已经持有 recorder 的对象自动写入当前 session，不绑定对象创建时的环境变量或日志目录；
- 停止时先阻止新事件进入，再等待已经取得当前 session 引用的短临界记录完成，最后排空并关闭文件；
- 每条事件携带 session generation，禁止停止后的迟到事件污染下一次 session。

不得继续采用“组件构造时读取环境变量，未启用就永久 disabled”的模型。

### 1.4 WinAPI 观测组件的交付和加载方式

WinAPI observer 保持独立 DLL 模块边界，产物名固定为 `yddr-winapi.dll`。DLL 不向其他进程注入，通过宿主进程自身调用 `LoadLibraryW` 加载，并通过固定、版本化的 C ABI 完成 initialize、start session、stop session、query status 和 shutdown。

`rust-cli` 第一轮联调使用开发期旁置加载：

- `rust-cli.exe` 与 `yddr-winapi.dll` 直接放入 `vm_win11` 上同一个测试目录；
- `rust-cli` 开始诊断时检查自身可执行文件所在目录是否存在该 DLL；
- DLL 存在时校验 ABI/版本后加载并启用 WinAPI provider；
- DLL 不存在时仍允许启动 Rust 产品事件、资源采样和日志 store，但 manifest/status 必须明确记录 `winapi_provider=unavailable`，本次不产生 WinAPI 事件；
- DLL 存在但损坏、ABI 不匹配或初始化失败时必须报告 provider failure，不能把它伪装成“文件不存在”的正常降级；
- 该旁置能力只用于 `rust-cli` 开发联调，不要求把 DLL 编译成 `rust-cli` 资源。

`tauri-client` 正式产品交付采用资源内嵌和自动加载：

- DLL 作为 `tauri-client` 构建资源进入正式产物，DLL 与主程序版本固定配对；
- 主实例启动时由 Tauri 后端解析唯一的 `~/.yumedisk/` 根目录，并将 DLL 固定部署为 `~/.yumedisk/yddr-winapi.dll`；
- 启动时比较内嵌字节与目标文件的 SHA-256；文件缺失或 hash 不同时在同目录写临时文件并原子替换，hash 相同时直接加载且不重复写盘；
- DLL 加载并完成 ABI 初始化后安装进程唯一的 `DiagnosticSessionManager`，默认日志根目录固定为 `~/.yumedisk/log/`；
- 框架安装后 manager 必须保持 `Stopped`；在后续动态开关接入前，不启动 provider、不创建 session，也不写任何诊断日志；
- DLL 使用静态 MSVC runtime，用户不需要额外安装运行库；
- stop 只停止记录、等待 hook 调用退出并排空事件，不在进程运行中冒险 `FreeLibrary`；后续 start 复用已经加载的同版本 DLL；
- `tauri-client` 正常产品路径只有“内置资源 + 自动加载”一条；不会在用户目录旁搜索可替换 DLL；
- 外置 launcher 只保留在历史归档中，不作为兼容入口并存。

Windows 原生不支持直接对普通 DLL 字节执行 `LoadLibraryW`。本轮不实现自定义 PE manual mapper；资源 DLL 必须先安全释放到私有目录再加载，避免为了“纯内存加载”引入新的高风险装载器。

### 1.5 WinAPI 覆盖口径

“完整 WinAPI 观测”指产品用户态模块跨入 Windows 系统边界时，能够覆盖当前诊断领域并对未覆盖项给出可审计清单；不把“盲目 hook Windows 所有导出函数”当成可验证目标。

首版正式覆盖域至少包括：

- Winsock 建连、收发、poll/readiness、overlapped 提交、完成、取消、错误获取和关闭；
- Win32/NT 文件读取、写入、创建、打开、关闭、等待、取消和完成；
- `DeviceIoControl`、`NtDeviceIoControlFile` 及其 pending/completion 链；
- thread/process 创建、退出、等待、睡眠、事件、互斥、信号量和 timer；
- DLL 加载、动态符号解析、异常和进程终止；
- virtual alloc/free/protect、file mapping、map/unmap view 和可稳定观测的 heap 摘要边界；
- QPC、FILETIME 等用于时间校准的系统时钟入口。

对每个被 hook 的 API 必须有显式签名和返回语义，不能用一个不理解调用约定和参数布局的通用 trampoline 猜测。构建或测试阶段应生成产品模块 WinAPI import 覆盖报告，至少列出：

- 当前导入的 Windows API；
- 已观测 API 及所属 provider；
- 明确排除 API和原因；
- 通过 `GetProcAddress` / `LdrGetProcedureAddress` 动态取得、需要运行时跟踪的 API；
- 新版本相对上一版本新增但尚未分类的系统入口。

以后程序逻辑变化或引入新的 Windows API 时，覆盖报告必须直接暴露缺口；增加支持只需要在对应原生 provider 中增加签名、事件字段和测试。

### 1.6 事件、时钟和关联模型

所有 provider 共用一个版本化事件 envelope，至少包含：

- schema version、provider ID、event kind 和 sequence；
- diagnostic session ID、incident ID 和 session generation；
- process ID、系统 thread ID、可选产品线程名；
- QPC/单调时间戳、必要时的开始和结束时间；
- operation ID、request ID、frame ID、session ID、SCSI request ID 等可选关联字段；
- result、raw OS error、状态码、请求/完成字节和 provider 固定 payload；
- 可选 stack ID、module generation 和 snapshot ID。

本机事件排序以 QPC/单调时钟为准；session 启动时记录 QPC 与 UTC FILETIME 的同点采样，用于日志目录、跨文件和人工时间对齐。不能使用会回拨的 wall clock 直接计算业务耗时。

异步工作必须显式传播 operation/correlation ID。线程 ID 只能说明“当时在哪个线程执行”，不能代替跨线程 request、queue、completion 和 callback 的因果关系。

### 1.7 调用栈、线程和内存变化

调用栈至少分为三类：

1. WinAPI hook 返回错误、调用过慢或位于事故窗口时，捕获当前用户态原始调用栈；
2. 产品运行时的关键错误决策、状态转换和长尾 span 捕获调用栈；
3. 低频线程/执行采样补充“不经过已 hook API 的 CPU 运行路径”，具体实现必须先验证不会通过长时间 suspend 业务线程制造新的故障。

热路径只保存原始地址或去重后的 stack ID。模块枚举、PDB 查找、符号化和文本格式化全部在日志线程或离线分析阶段进行。没有 PDB 时仍须保留 module、RVA 和原始地址，不能因为符号缺失丢弃栈。

内存观测至少包括：

- 周期性 process working set、private bytes、commit、virtual size、page fault、handle count、thread count 和 process I/O counters；
- virtual alloc/free、mapping 和保护属性变化；
- recorder 自身 ring、writer buffer、日志文件和 dropped event 指标；
- 可控开销的 heap 摘要或分配采样接口；
- 事故窗口或手动停止时可请求的增强 snapshot。

首版不默认对每一次 heap allocation 抓完整调用栈，也不默认生成 full-memory dump。高频分配 hook 极易递归进入记录器并显著改变程序时序；完整 allocation trace、heap diff 和 dump 应建立在统一 provider/snapshot 接口上，经过开销验收后再启用。

### 1.8 记录热路径和文件格式

记录器对被观测程序的影响必须有结构性约束：

- hook 和产品 event 热路径不执行文件 I/O、PDB 符号化、压缩或字符串格式化；
- 不在 hook 内持有可能与业务、loader、heap 或日志线程互锁的普通 mutex；
- hook 进入后先保存并在返回前恢复 `GetLastError` / `WSAGetLastError` 契约；
- 使用 thread-local reentry guard，禁止记录器调用 Windows API 时递归记录自身；
- 事件进入固定容量、有界、非阻塞 ring；容量耗尽记录 dropped counter，不能等待日志磁盘；
- control、error、incident 与高频普通事件至少分开预算，普通事件洪峰不能覆盖事故边界；
- stack、module、string 等重复数据通过 ID 字典去重；
- 文件按大小轮换，并设置单 session 总容量上限；达到上限时必须记录明确状态并优先保留事故窗口，不能无限占满用户磁盘。

日志采用可恢复的 append-only 二进制 chunk 作为事实源，停止后生成便于人工查看的摘要。进程异常退出时，分析器能够读取最后一个完整 chunk，不能因为尾部半写导致整个 session 无法解析。

建议的当前目录内容为：

```text
manifest.json
events-0001.bin
events-0002.bin
dictionary.bin
summary.txt
complete.marker
```

`manifest.json` 记录应用、Rust crate、AppKernel、KMDF/SCSI 版本，操作系统、架构、进程、session、schema、启用 provider、时间校准、日志容量和隐私策略。`complete.marker` 只能在所有 provider 停止且日志线程完成最终 flush 后创建。

### 1.9 事故和 Drop Debug

完整记录 session 与事故窗口不是两套日志系统。统一 recorder 应支持：

- session 持续记录紧凑事件和周期指标；
- recorder 保留有界近期现场，事故触发时标记 incident 并提升后续窗口记录密度；
- transport 断开、session invalid、watchdog/drop、未处理异常和显式错误决策可以触发 incident；
- incident 请求各模块通过统一 snapshot 接口提交队列深度、在途请求、连接状态、缓存状态和计时器状态；
- snapshot 回调不得执行无界等待或在共享业务锁内做文件 I/O；
- 同一事故的 WinAPI、应用 trace、资源指标和 snapshot 使用同一个 incident ID；
- stop 时仍生成一次最终状态快照，便于在未掉盘场景验证记录完整性。

以后新增某模块的 drop debug 时，只实现该模块的 snapshot 数据和触发条件，不新建专用日志线程、专用目录和另一套格式。

### 1.10 隐私、安全和范围边界

- 不记录领盘码、认证 secret、密钥、文件内容、网络 payload 或用户写入数据；默认只记录长度、offset、状态和经过审查的标识。
- 文件路径、服务器地址、用户名等可能敏感的字符串必须有统一脱敏或 hash 规则，不能由各 provider 自行决定。
- `tauri-client` 的资源 DLL 只从当前可执行文件内置字节释放，加载前验证版本、hash 和目标路径；不在正式产品目录搜索用户可替换的同名 DLL。
- `rust-cli` 开发联调只检查自身目录下明确命名的 `yddr-winapi.dll`，并验证 ABI/版本；该旁置路径不进入 `tauri-client` 产品流程。
- 日志目录使用当前用户权限，不自动上传、不自动共享。
- 本轮不实现断点、单步、寄存器修改、进程内存修改或任意进程注入。
- 本轮不改 KMDF/SCSI 驱动。若未来出现只能在内核层区分的问题，再单独设计 WPP/ETW/上报方案，不在当前框架里预留一套虚假驱动接口。
- 本轮不自动控制远端 server trace。服务端现场仍由服务端独立记录，后续如需端到端对齐，只复用 correlation 和时间语义。

### 1.11 完成判定

本 TODO 完成必须同时满足：

- 普通用户只通过设置界面即可开始、停止并找到一次完整日志 session；
- 正式安装/分发只需要 `tauri-client` 产物，不需要附带脚本、launcher 或手工 DLL 注入步骤；
- `rust-cli` 能通过同目录可选 `yddr-winapi.dll` 先完成诊断核心、API 观测和日志完整性验收，DLL 缺失时仍能明确运行非 WinAPI providers；
- 开始记录时无需重新挂载磁盘、重建连接或重启程序；
- 未增加业务专用事件时，仍能看到 WinAPI、调用栈、线程、模块、内存和事故前后时间线；
- 增加少量业务 event/snapshot 后，可以把 SCSI/应用请求、缓存、network-core frame、WinAPI 和错误决策关联到同一 operation/incident；
- disabled、running、stopping、异常退出、ring 满、日志容量满和 DLL 初始化失败都有明确状态和回归测试；
- 记录器不会改变被 hook API 的返回值、last-error、pending/completion 或关闭语义；
- 997 用户机联测无论是否再次掉盘，都能完成日志完整性验收；如再次掉盘，日志能够还原系统调用返回、应用层后续决策和最终掉盘路径；
- 正式文档、构建说明、日志格式和用户操作说明与实现一致。

## 2. 当前现状

### 2.1 当前主线

- `master` 当前位于 readiness/nonblocking/TLS I/O pump 收束后的实现，业务连接阶段已经不再使用 `10ms SO_RCVTIMEO` 轮询，也不再先处理发送队列再读取 socket。
- 当前主线没有恢复旧 trace、drop-debug、外置 launcher 或旧 transport 诊断分支；`rust-cli` 使用可选旁置 DLL联调，`tauri-client` 使用内嵌资源和 `~/.yumedisk/yddr-winapi.dll` 唯一正式装配路径。
- 历史诊断代码保存在远端 `archive/trace-debug-dll-20260803` 分支，没有丢失，但不属于当前生产主线。

### 2.2 已有可复用经验

归档版本已经验证过以下能力和经验：

- Rust trace 使用独立线程、固定容量 control/data ring、单调时间、operation/frame/request/session ID 和 dropped counter；
- drop-debug 能在连接收束时输出队列、在途请求、计时器和 transport 状态；
- Rust diagnostic 能建立 incident、记录系统错误、应用调用栈和事故后的应用层动作；
- 外置 WinAPI DLL 已覆盖 Winsock、Win32/NT 文件和设备 I/O、overlapped completion、pending、wait、last-error、模块栈和事故窗口；
- DLL hook 已验证真实 `WSARecv -> 997 -> completion` 与 `NtReadFile -> STATUS_PENDING -> wait -> IO_STATUS_BLOCK` 链；
- 约 `400MB` 的 WinAPI 日志已经证明全量文本化和高频栈记录会快速放大体积，后续必须采用二进制、去重、分片和分级增强。

这些代码只能作为能力来源和测试参考，不能整块 cherry-pick 回当前 transport：归档实现建立在旧 I/O 结构上，直接恢复会重新引入已经删除的诊断路径和冲突。

### 2.3 现有方案的结构缺口

- `windows/yddr` 已具备基础 schema、动态 session 生命周期、有界 recorder/collector、可恢复 store、统一产品运行时接口、进程观测 provider，以及模块化 `yddr-winapi.dll` 的宿主加载/provider 闭环；旧环境变量、外置 launcher 和各组件独立 controller 均未恢复到主线。
- WinAPI observer 已按 network、file/device、wait/sync、thread/process、module/exception、memory/time 和 error 域拆分；主程序及同目录产品 DLL 的普通/ordinal import、`GetProcAddress` / `LdrGetProcedureAddress` 动态解析均进入固定容量 coverage registry，当前 Release/Debug 产品构建为 `0 unknown / 0 failed`。
- WinAPI coverage 已作为版本化事件和字典进入统一 session，并提供离线报告；停止阶段 coverage 使用独立 final reserve，普通事件达到 session 容量后仍能完整收束。997 pending、996 incomplete、10035 WouldBlock 和仅处于 incident 上下文的事件不会挤占 critical 队列。
- `ProcessObserver` 已用唯一低频线程采集 working set、private/commit、虚拟地址分类、handle/thread/heap、进程 I/O、recorder 队列/落盘/丢弃量和协作式 allocation counters；只在变化、heartbeat、initial/final 边界写事件，停止可由条件变量立即唤醒并在 deadline 超时后保留 worker 供重试。
- 产品事件与 WinAPI 事件已共用 session 级 stack/string/module ID 空间；非零结果、incident、abandoned/慢 span 和显式事件可记录调用栈。首版明确采用 `EVENT_STACKS_ONLY`，不使用 `SuspendThread`、PSS 或默认 ETW 去周期暂停业务线程。
- 模块记录已包含 load/unload、base/size、路径 hash、build ID 和 PDB GUID/age，且不泄露完整路径；离线 `StackReport` 可合并周期模块身份与 WinAPI 即时模块事件，正确处理 unload/base reuse，将 raw frame 映射到 module/RVA，并允许按身份注入符号解析器。
- 当前已经建立进程唯一 incident coordinator。产品错误、非预期慢调用、WinAPI 真实失败、transport/session 失效、cache failure 和 drop 决策共用一个 5 秒事故窗口与主 incident ID；窗口内触发只做 join，结束时写事件计数、snapshot 结果和 close reason summary。
- incident worker 已异步完成事故开始、事故结束和 session final snapshot；snapshot registry 使用 RAII registration，回调只允许有界 `try_lock` 与数字转换，锁竞争、失败、超预算和落盘拒绝均有明确状态。停止阶段通过 final reserve 保留事故收束，不依赖普通事件剩余容量。
- BackendRust、network-core 和 cache 已分别公开中立的弱引用数字快照，不反向依赖 YDDR。现场覆盖 AppKernel/Backend 队列、网络 pending/heartbeat/三级发送队列/当前 frame/TLS I/O pump、DiskSession 生命周期，以及 cache dirty/temp/pre-write/job age/heavy-I/O；不记录地址、disk ID、路径、payload、领盘码或 secret。
- `rust-cli` 已完成 snapshot 注册和 transport/session/cache/drop/AppKernel 故障入口适配；transport 在状态销毁前提交 inline 快照，产品触发可加入 WinAPI 已开启的同一 incident。进程退出顺序固定为先完成 YDDR final snapshot，再销毁 `CliHost` 中的 Backend/network/cache 对象。
- `session-inspect` 已能汇总唯一 incident ID、产品/WinAPI 触发、summary、snapshot source/kind/phase 与 unavailable/failed/budget 状态；`vm_win11` 的容量、正常挂载、空闲断连和读负载断连 session 均已验证 complete、snapshot 无丢弃且 stop 不死锁。
- 当前全量 wait/sync 观测在驱动 I/O 洪峰下仍会快速放大普通事件量并触及 session 容量；普通/critical 隔离和停止收束已经成立，但采样、聚合和开销分级仍需在后续验收项完成。
- `tauri-client` 已在主实例启动早期完成资源 DLL构建、内嵌、SHA-256 复用/原子替换、required load、默认日志根目录和停止态 manager 安装；当前尚未接入关键业务事件、snapshot registration、后端诊断命令和设置界面的开始/关闭入口。
- 当前设置界面只有“通用”和“关于”，没有诊断 session 状态或 start/stop 命令面。

### 2.4 997 验收基线

- 用户机曾在旧版本抓到 Windows 997，并且现有 DLL 能识别 overlapped pending、completion 和应用后续错误获取。
- 当前 readiness/nonblocking 改造可能已经消除原触发条件，后续不能把“必须再次掉盘”作为记录器通过条件。
- 若用户机不再掉盘，仍可通过正常磁盘读写、网络 I/O 和开始/停止流程检查 API 覆盖、调用栈、内存采样、correlation、事故/最终 snapshot、文件收束和 dropped counter。
- 若再次掉盘，则使用同一份日志检查是否仍存在 997、其他 WinAPI 错误、应用错误映射、session invalid、watchdog 或新的长尾路径。

### 2.5 当前明确不做

- 不在本轮给 KMDF/SCSI 增加 trace、调试协议或日志上报；
- 不恢复旧环境变量/位置参数日志目录作为并行生产入口；`rust-cli` 保持面向联调的诊断 start/status/stop 命令，并统一使用 `~/.yumedisk/log`；
- 不保留“外置 launcher 模式”和“内置设置模式”两套正式产品流程；
- 不先做自动上传、日志中心、远程控制或动态插件系统；
- 不为尚未出现的问题提前 hook 每一种 Windows 子系统或默认开启完整 heap allocation trace。

## 3. 工作内容

本节按开发顺序排列。完成一项后按工作流归档到当日 `docs/progress`，并从当前 TODO 中删除已完成内容；首项始终代表当前优先工作。

### 3.3 在 tauri-client 关键路径接入产品观测

- 先盘点 `rust-cli` 已经使用的 BackendRust、network-core 和 cache 中立 snapshot/observer 接口；`tauri-client` 只做宿主装配和语义映射，不复制底层状态，不为同一现场再写一套快照实现。
- 在应用启动、网络连接获取、远端 session 打开/关闭、磁盘挂载/拔出、SCSI/Backend 请求、cache 作业、transport 断连、session invalid、watchdog/drop 决策等稳定边界接入 event、span、state transition、incident 和 snapshot registration。
- 为跨线程、跨队列和异步完成传播 operation/request/session 等关联标识；线程 ID 只作为执行现场，不代替因果关联。
- 真实终态错误、异常状态转换和明确长尾记录调用栈；正常高频请求只保留必要时序与计数，不在热路径格式化文本、符号化或同步写文件。
- snapshot provider 继续使用弱引用、RAII 注销、有界 `try_lock` 和数字字段；不得为了诊断延长磁盘、session、cache 或 Backend 对象生命周期。
- manager 为 `Stopped` 时所有插点只经过统一 disabled 快速判断，不创建线程、session 或文件；本步骤不增加设置 UI、Tauri command 和动态启停入口。
- 观测字段遵守隐私边界，不记录领盘码、认证材料、payload、文件内容、完整路径和可还原用户身份的原始字符串。

验收：隔离测试 session 能把关键路径事件与已有中立快照关联起来；停止态运行不产生 session 或日志文件；现有挂载、读写、断连和退出行为不因插点改变。

### 3.4 接入设置界面动态启停

- 后端增加 query diagnostic status、start diagnostic 和 stop diagnostic 三个最小命令。
- 设置页增加“诊断”区域，严格复用现有 Element Plus 组件和项目样式。
- 未运行显示“开始生成日志”，运行时显示“关闭生成日志”；显示状态、开始时间和实际目录。
- Starting/Stopping 防重复操作；窗口关闭再打开时从后端重新读取唯一状态。
- 应用退出流程调用有界 stop；停止超时时将 session 标记 incomplete，不让退出永久卡住。
- 本轮不增加上传、压缩分享、复杂模式选择和 provider 开关 UI。

验收：UI 与后端唯一 manager 状态一致；重复点击、命令失败、应用退出和重新打开设置页测试通过。

### 3.5 自动化测试、开销验收和 997 用户机联测

自动化测试至少包括：

- session 状态机、generation、目录、schema、rotation、capacity、incomplete 和恢复解析；
- recorder disabled、ring 满、collector 慢、stop race 和应用退出；
- DLL 资源完整性、自动加载、ABI、重复启停和错误回滚；
- `rust-cli` 同目录 DLL存在/缺失/损坏/ABI 不匹配四种装配结果；
- hook reentry、last-error/WSA error 保持、异常、模块加载和应用退出；
- Winsock 同步/nonblocking/overlapped/IOCP、文件/设备 pending/completion 和取消；
- stack 原始地址、module/RVA、符号可用/不可用两条路径；
- process memory、virtual memory、heap summary/sampling 和 recorder 自身内存稳定性；
- Tauri 命令和设置界面状态；
- release 构建产物确实内含正确版本 DLL，不允许拿旧产物联测。

开销验收必须分别测 disabled 和 enabled：

- disabled 不启动日志线程、不创建 session 文件，基础 recorder 只保留极低成本判断；
- enabled 下 hook/event 不同步等待文件，记录洪峰只增加 dropped counter；
- 对 wait/sync 等高频普通事件建立分级、采样或聚合策略，保留总量、长尾、错误和 incident 边界，同时避免正常驱动 I/O 在数分钟内耗尽默认 session 容量；
- 对固定网络和文件 I/O probe 比较未启用/启用时的吞吐、长尾、CPU 和内存变化；
- 诊断启用后不得改变 pending、WouldBlock、997、error mapping 和连接关闭结果。

用户机 997 验收分两种结果：

1. **没有再次掉盘**：验证 session 完整、WinAPI 覆盖、调用栈、应用位置、内存变化、correlation、最终 snapshot、dropped counter 和 stop 收束全部到位。
2. **再次掉盘**：在上述完整性成立的前提下，进一步分析 997 或其他错误从系统返回、应用层处理、session/transport 决策到最终掉盘的完整链路。

联测日志只由用户执行“开始生成日志 -> 正常使用 -> 关闭生成日志”产生，不要求用户安装 WinDbg、运行脚本或理解调试命令。

正式发给用户前，先在 `vm_win11` 完成 `rust-cli + yddr` 同目录联测；`tauri-client` 资源内嵌、设置 UI 和真实自动挂载只承接已经通过的 recorder 能力。

### 3.6 正式文档和归档收束

- 更新 Tauri 设置、运行时结构、Windows 构建、日志格式、隐私边界和用户操作正式文档。
- 记录资源 DLL 的构建、版本、hash 和发布验证流程。
- 提供内部日志解析和故障分析说明，但不要求普通用户手工解析。
- 每完成一个子步骤即时写入当日 progress，并从本 TODO 删除已完成内容。
- 总目标完成后将本 TODO 标记归档，不保留旧环境变量、外置 launcher 或临时诊断主线的正式入口。

## 4. 开发原则约束

本节对应 [开发原则](../development/development-principles.md)、[运行时结构约定](../development/runtime-structure.md) 和 [工作流](../development/workflow.md)。

### 4.1 极简核心原则

- 首轮只提供一个“开始/关闭生成日志”模式，不提前设计用户可配置 provider、动态插件、远程上传和多套 profile。
- 最小闭环是 session manager、统一事件、一个 collector、一个 store、基础产品事件、内置 WinAPI provider、资源指标和设置入口。
- stack、memory、incident 都接入同一事件与文件主链，不分别再造日志系统。
- UI 直接复用 Element Plus 和现有设置页样式，不创建自定义组件体系。

### 4.2 激进更新和删除优先

- 当前主线只保留新的动态 session 模型，不恢复旧环境变量、命令行 log dir、每组件 controller 和外置 launcher 生产路径。
- 归档代码只提取已经验证的最小能力，不能通过兼容桥把旧 transport/trace 整体接回。
- recorder core、schema 和 DLL ABI 只有一套；`rust-cli` 同目录 DLL是开发联调装配，`tauri-client` 资源 DLL是唯一正式产品装配，不演化为两套 observer 实现。
- 不再并行实现“原生代码静态链接进 EXE”和“资源 DLL”两种正式方案；当前 observer 模块边界固定为 DLL。
- 发现 hook 或 writer 旧结构妨碍低侵入时直接重写，不在 3583 行单文件外继续叠 helper。

### 4.3 单一真实来源原则

- `DiagnosticSessionManager` 是 Running/Stopped、目录、generation 和 provider 生命周期唯一状态源。
- `DiagnosticHub` 是活动 recorder sink 的唯一入口；业务组件不各自保存 enabled 和路径真状态。
- event schema、provider ID、API ID、stack/module ID 和隐私分类各有唯一 registry。
- incident coordinator 是 incident ID 和增强窗口的唯一决策点。
- collector/store 是日志分片、容量、flush、complete marker 和 dropped 汇总的唯一 owner。

### 4.4 边界闸口原则

- start 请求在后端一次性完成目录、空间、DLL、ABI、provider 和状态校验，核心运行时只接收合法 session。
- WinAPI hook registry 是签名、参数、返回和错误语义唯一闸口；未知签名不安装 hook。
- recorder admission 是事件大小、provider、generation 和容量的唯一闸口。
- privacy policy 是字符串、路径、地址和标识能否落盘的唯一闸口，provider 不自行绕过。
- 二进制 reader 在 schema/chunk 边界统一处理未知版本、尾部半写和损坏数据。

### 4.5 结构重构和层次依赖

- 诊断核心只能依赖基础系统能力，不能反向依赖 network-core、缓存或 Tauri UI。
- 产品模块通过窄 recorder/snapshot 接口向下记录；诊断核心不得调用业务 handler 或控制业务状态。
- Tauri 层只负责命令、资源 DLL 装配和 UI 状态展示，不持有事件队列与 writer 细节。
- `rust-cli` 只负责 CLI 命令和可选旁置 DLL发现，不复制 `yddr` session、store 或 provider 状态。
- C/C++ WinAPI observer 按 lifecycle、hooks、domains、pending、stack、ring 和 bridge 等最小组件目录组织，不继续使用职责混杂的大单文件。
- 文件接近或超过 1000 行、共享前缀开始成组时立即按目录继续拆分，不靠前缀平铺模拟模块。
- 本轮不设计动态第三方 provider 插件；“可扩展”只表示内部新增明确 provider/event 的成本低。

### 4.6 运行时、锁和故障隔离

- hook、recorder、collector、sampler 和 stop worker 各自有明确 owner、停止条件和唤醒路径。
- 业务线程不等待日志线程；日志线程失败不能关闭磁盘、网络连接或改变业务错误。
- hook 内禁止普通堆分配、日志 I/O、PDB、无界锁和可能递归的复杂 Windows 调用。
- collector 批量 drain 的边界必须明确；stop 只等待有界收束，不能让应用退出永久卡住。
- ring 溢出、文件失败、容量满和符号化失败都进入诊断状态，不传播成业务 I/O 错误。
- 记录器不得吞掉、改写或重新解释原始系统错误。

### 4.7 测试覆盖原则

- 每个 hook 都要测试原始返回值、last-error、pending、completion、取消、递归和并发语义。
- 重点覆盖 start/stop 与业务 I/O 并发、DLL 加载与模块加载并发、ring 满、磁盘慢、异常退出和 session generation 竞争。
- 时序测试使用 barrier、事件和可控 probe，不以随机 sleep 作为唯一证明。
- 既验证日志“记录到了什么”，也验证启用/关闭诊断没有改变被测程序结果。
- 997 用户机联测是现实验收，不替代本机可重复的 API lab 和自动化测试。

### 4.8 文档跟随实现原则

- 本 TODO 只保留未完成工作；每完成一项立即归档，不追加历史流水账。
- 正式文档只描述当前唯一产品路径，不把归档 DLL、旧环境变量和临时启动脚本写成仍受支持能力。
- 日志 schema、目录、容量、隐私、DLL 资源和 UI 行为变化时必须同步文档。
- 驱动诊断若未来成为真实需求，另开 TODO；不在本文提前保留无实现接口。
