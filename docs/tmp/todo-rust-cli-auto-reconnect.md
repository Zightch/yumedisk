# rust-cli 网盘自动重连实验 TODO

本 TODO 记录本阶段“网络连接断开后，客户端保持网盘逻辑挂载并自动恢复”的设计和执行范围。

本阶段先以 `rust-cli` 作为实验宿主，验证 `network-core` 的连接恢复、重新认证、重新打开 session 和读写挂起/恢复语义。协议 wire format 不作任何修改；完成 rust-cli 实验并取得稳定证据后，再评估 `tauri-client` 的接入。

## 1. 目标要求

### 1.1 保持网盘逻辑挂载

- `auth` 增加一个可选的自动重连参数，用于声明本次认证得到的网盘是否允许自动重连。
- 默认值必须是关闭，确保未显式要求自动重连的现有命令继续保持当前行为。
- 自动重连开启后，TCP 连接或可恢复通信故障不能立即让网盘进入无效状态，也不能立即触发本地 target 删除。
- 网络波动期间，rust-cli 进程、逻辑网盘对象和本地 target 继续存在；当前阶段至少要能从 shell 状态和测试日志中确认这一点。
- 自动重连只改变网络故障期间的生命周期策略，不改变正常挂载、读写、关闭和退出的既有命令语义。

### 1.2 断线期间挂起业务 I/O

- 自动重连网盘进入 `Suspended/Reconnecting` 状态后，新的读写请求必须等待恢复，不得直接返回“session 不存在”“网络不可用”之类的业务失败。
- 断线前已经提交但尚未收到回应的读写请求不能简单丢给调用者；应保留逻辑操作，等待恢复后按规则继续完成。
- 读取和固定偏移覆盖写需要支持在新物理 session 上重试。
- 等待中的操作必须能被用户主动 `close`、拔出或进程退出打断，不能因为自动重连而永久阻塞关闭流程。
- 网络恢复成功后，挂起的操作和恢复后新到达的操作要重新回到可控的执行序列，不能因为多个重连 worker 或多个 session 交错而破坏请求顺序。

### 1.3 重新执行完整认证和开盘流程

断线恢复不能复用旧 TCP 连接、旧 TLS 状态或旧 `session_id`。每次建立新的物理连接后，对每个需要恢复的逻辑网盘重新执行：

```text
connect
-> AuthStart
-> AuthFinish
-> SessionOpen
-> SessionDescribe
-> 校验盘元数据
-> 替换逻辑 session 的物理绑定
-> 唤醒挂起 I/O
```

具体要求：

- 不新增协议命令、字段、状态码或服务端专用恢复握手。
- `auth` 仍然使用现有领盘码推导 `disk_id` 和认证证明。
- `SessionOpen` 仍然使用新认证得到的 `auth_id`。
- 新 `session_id` 只在新连接上有效，不能把旧 `session_id` 带到新连接继续发送数据请求。
- 新连接的 `AuthStart/AuthFinish/SessionOpen` 继续遵守当前 auth/open 互斥语义。
- 成功 `SessionOpen` 后必须继续 `SessionDescribe`，不能仅凭 open 成功就恢复数据面。

### 1.4 严格区分可恢复和不可恢复故障

- TCP 断开、连接建立暂时失败、heartbeat 超时、TLS I/O 中断和恢复阶段的临时 open 冲突，应进入重连流程。
- 认证凭据无效、协议帧损坏、协议状态不可恢复、硬盘元数据变化和明确的 session close，应进入终态处理；`backend_id` 按 4.5 的跨 storer 重启策略单独处理。
- 用户主动关闭、拔出和进程退出属于取消/关闭，不得被识别为网络故障并重新拉起连接。
- 故障分类必须由类型化错误或明确的枚举状态完成，不能依赖错误字符串包含关系。
- 终态决策必须按单个逻辑网盘隔离；一个网盘恢复失败不应无依据地删除同一服务器上的其他网盘。

### 1.5 保证本地心跳和关闭能力

- 重连等待、远端读写和恢复重试不能持有会阻塞 shell、关闭或其他网盘状态操作的全局锁。
- 连接断开后旧接收线程、心跳线程、writer 和 pending waiter 必须有确定收束路径。
- 新旧连接的事件、回应和断开回调必须按 connection generation 隔离，旧连接的迟到回调不能关闭或覆盖新连接。
- 用户执行关闭时，即使当前处于重连退避或 I/O 挂起，也必须能唤醒等待者并确定退出。

## 2. 当前现状

### 2.1 rust-cli 的命令入口

当前 `windows/rust-cli/src/cli/shell.rs` 的 `auth` 语法是：

```text
auth <server_url> <claim_code> [target=<id>|<id>] [cache=<true|false>] [reconnect=<true|false>]
```

当前解析行为包括：

- `server_url` 和 `claim_code` 必填。
- `target` 可以使用键值形式或位置形式，默认选择第一个空闲 target。
- `cache` 默认开启。
- 未知键、重复键和非法布尔值直接报错。
- 当前已支持 `reconnect=<true|false>`；缺省仍为 `false`，所以普通 auth 行为不变。

参数名称、帮助文本、错误提示和单元测试必须保持一致；不另造第二套位置参数含义。

### 2.2 当前挂载链由物理连接和逻辑 session 分层承接

当前 `windows/rust-cli/src/cli/host.rs` 的网络挂载流程大致是：

1. 通过 `NetworkMountRegistry` 按 server URL 获取或复用 `GatewayRuntime` 及其当前 `GatewayConnection`。
2. 使用 `ConnectionAuthenticator` 执行 `AuthStart/AuthFinish`，获得一次性 `AuthGrant`。
3. 使用 `SessionOpener` 执行 `SessionOpen`，获得 `session_id`。
4. 用 `DiskSession::new` 绑定非重连逻辑 session；开启自动重连时，使用共享 `GatewayRuntime` 注册可恢复逻辑 session。
5. 使用 `SessionDescriber` 获取盘大小、只读属性和 backend 身份。
6. 创建 `NetworkMedia`，再交给 `BackendRust` 创建 managed disk。
7. 保存当前 session 和挂载信息，用于读写、通知和关闭。

当前 `NetworkMountResult` 返回 target、服务器、disk、session、容量、只读、缓存和自动重连策略。`NetworkMountRegistry` 按规范化 server URL 复用 `GatewayRuntime`；runtime 持有当前物理 `GatewayConnection`、generation、共享控制 lane 和唯一重连 worker，逻辑 session 只保存自己的恢复凭据、metadata 和可替换 binding。

### 2.3 auth 结果已经补齐重新认证材料

`windows/network-core/src/connection_authenticator.rs` 当前对外主要提供 `AuthGrant`，其中包含 `disk_id` 和当前连接生成的 `auth_id`。`auth_id` 绑定当前 connection，不能用于新连接；`AuthGrant` 本身也不包含重新计算 `AuthFinish` 所需的领盘码认证材料。

当前已新增 `AuthCredentials`，自动重连逻辑不再只保存旧 `AuthGrant`，而是在逻辑网盘存活期间保存可重新执行认证所需的最小认证材料：

- 经过解析的 `disk_id`；
- 用于重新生成 proof 的认证 verifier 或等价材料；

自动重连开关、服务器地址、运行时网络配置和断线前确认过的盘元数据由 `ReconnectSession`/`GatewayRuntime` 分别持有，不混入认证凭据类型。

原始领盘码不写入日志、诊断快照或普通状态输出；凭据材料只在逻辑网盘存活期间保留，并在关闭、拔出和进程退出时释放。是否引入内存清零能力要结合当前 Rust 类型和依赖确定，但不能为了方便把 secret 复制到多个业务对象。

### 2.4 物理连接仍然一次性，逻辑 runtime 负责恢复

当前 `windows/network-core/src/gateway_connection.rs` 的断线收束会：

- 关闭 transport；
- `fail_all_pending()`；
- 将等待中的请求唤醒为错误；
- `reset_lifecycle()`，清空 active sessions 和 auth grants；
- 触发断线回调和诊断回调。

当前连接对象仍带有 receive loop、heartbeat loop 和 disconnect-once 状态，一次实例只服务一次物理连接生命周期。已落地的 `GatewayRuntime` 不在旧对象上复用 socket，而是创建新 `GatewayConnection`，并按 generation 隔离旧连接事件、pending 和 lifecycle 状态。

### 2.5 DiskSession 已支持可替换 binding，但仍是同步调用面的阻塞等待

当前 `windows/network-core/src/disk_session.rs`：

- 非重连 `DiskSession` 继续固定持有一次物理 `GatewayConnection` 和 `session_id`；
- 自动重连 `DiskSession` 通过 runtime 注册逻辑 session，`ensure_usable()` 在 availability gate 上等待恢复；
- `ReadAt` 和固定偏移 `WriteAt` 在断线边界后重新取得 binding，并在恢复后使用新 session 重试；
- 等待通过条件变量退出，用户 close 可唤醒等待者。当前 API 仍是同步 read/write 调用，尚未把逻辑 I/O 显式收束为独立的有界请求队列。

这套实现已经覆盖 rust-cli 首轮断线恢复实验；Tauri 仍保持原有断线失效策略，暂不接入本阶段 runtime。

### 2.6 当前 Tauri 行为暂不纳入本阶段实现

当前 Tauri 的 `NetworkMedia`、连接池和事件 reconciler 仍会把 connection lost 传播成 runtime invalidation，并最终清理 Backend target。本 TODO 本阶段不修改 Tauri 业务编排，也不要求本阶段直接解决 Tauri 自动重连。

本阶段应先把可复用的连接/逻辑 session 能力在 `network-core` 中验证，并由 rust-cli 验证真实断线恢复。Tauri 的接入另设后续 TODO，避免两个宿主同时改变导致实验结果无法归因。

## 3. 工作内容

### 3.1 固化 auth 参数和恢复策略（已完成首版）

- 扩展 `AuthCommand`、`parse_auth_args`、auth 帮助文本和 `host.mount_network_disk` 调用链。
- 使用 `reconnect=<true|false>` 作为可选键值参数，缺省为 `false`。
- 拒绝重复 `reconnect`、非法值和未知参数。
- `NetworkMountResult`、挂载记录和诊断快照中明确显示该网盘的自动重连策略，但不显示领盘码或认证 verifier。
- 确认缓存开启时，缓存命中、后台回写和未完成的远端任务也遵守挂起/关闭语义；不能因为本地缓存绕过恢复状态闸口。
- 非自动重连网盘保留现有“connection 故障后失效”的行为，便于做 A/B 对照实验。

### 3.2 在 network-core 建立稳定的逻辑连接层（已完成首版）

当前已新增按 server URL 归属的 `GatewayRuntime`，并保留 `GatewayConnection` 作为单次物理连接对象：

```text
GatewayRuntime
├─ 当前物理 GatewayConnection
├─ connection generation
├─ reconnect supervisor
├─ 连接状态与停止通知
└─ LogicalDiskSession[]
   ├─ 恢复凭据材料
   ├─ 自动重连策略
   ├─ 预期元数据
   ├─ 当前物理 DiskSession/session_id
   └─ 挂起 I/O 与顺序控制
```

具体工作：

- 为每次物理连接分配单调递增 generation。
- 一个 `GatewayRuntime` 只允许一个 reconnect supervisor 取得重连推进权；`worker_started` 保证同一 runtime 不会启动多个 worker。
- 每次重连新建 `GatewayConnection`，重新启动该连接自己的 receive、heartbeat 和 writer 生命周期。
- 新连接完全 ready 前，不替换逻辑 session 的可用绑定。
- 旧 connection 的 disconnect callback 携带 generation；如果不是当前 generation，只能完成旧资源收束，不能改变新连接状态。
- `rust-cli` 按 server URL 复用 `GatewayRuntime`，并已用双逻辑盘测试确认同一轮断线只建立一个新物理连接。
- mixed policy 场景按逻辑盘处理：自动重连盘进入 suspended，未开启自动重连的盘按原规则终止；物理 connection 的恢复 worker不得因为某一个非重连盘而误删重连盘。

### 3.3 为逻辑网盘实现状态机和 availability gate（已完成首版）

逻辑网盘建议至少具备以下状态：

```text
Online
  -> Suspended
  -> Reconnecting
  -> Authenticating
  -> Opening
  -> Describing
  -> Online

任一恢复阶段
  -> Terminal

任一阶段
  -> Closing
```

状态要求：

- 状态由 `GatewayRuntime` 和其注册的 `ReconnectSession` 分层承接；`GatewayConnection` 只负责物理生命周期，`NetworkMedia` 和 rust-cli host 不维护第二份重连状态机。
- `Suspended/Reconnecting` 对外表示“暂时不可服务但仍然挂载”，不是错误终态。
- `Terminal` 只能由明确不可恢复错误、元数据不一致、用户关闭或退出等路径进入。
- `Closing` 优先级高于 reconnect；进入后禁止创建新连接和新 session。
- availability gate 使用条件变量、事件或等价通知机制；等待者在状态变化或关闭通知时被唤醒，不能依赖固定周期轮询。
- 新 I/O 必须先通过 gate 获取当前 generation/session binding；恢复中只能排队等待。
- 业务 I/O 完成前再次确认 generation 和逻辑状态，避免旧连接回应在断线边界后被错误提交。

### 3.4 实现重连流程（已完成首版）

重连 worker 的一次完整恢复尝试必须按以下顺序执行：

1. 观察当前 runtime 仍处于 `Recovering`，且没有进入 closing/terminal。
2. 使用退避策略建立新的 TCP/TLS 物理连接。
3. 让新连接完成 hello、reader、heartbeat 和 writer 的基本启动。
4. 按 runtime 共享的 auth/open control lane，逐个恢复自动重连逻辑盘。
5. 对每个逻辑盘使用保存的认证材料重新执行 `AuthStart/AuthFinish`。
6. 使用新 `auth_id` 执行 `SessionOpen`。
7. 使用新 `session_id` 执行 `SessionDescribe`。
8. 校验描述信息后，原子替换逻辑盘的物理 binding。
9. 标记该逻辑盘 `Online`，唤醒其 I/O gate。
10. 所有逻辑盘处理完成后，runtime 根据各盘状态决定保持 `Online`、继续 `Recovering` 或终止没有恢复资格的盘。

恢复调度必须允许已经恢复的盘先恢复 I/O，不要求同一服务器上的所有盘都完成后才能唤醒全部盘；但同一 connection 的 auth/open 互斥不能被并行恢复任务破坏。

### 3.5 处理服务端旧 session 清理窗口（已完成：代码、确定性测试与实机验证）

服务端可能要等 heartbeat watchdog 发现旧连接后才释放旧 session。新物理连接建立后，立即 `SessionOpen` 可能暂时得到 open reject。恢复路径必须把这类短期冲突视为可重试条件：

- 保持新 TCP 连接，不把临时 `OpenRejected` 立即升级为盘终态。
- 使用有限退避重试，不建立无限快速循环。
- 重试窗口至少覆盖服务端当前旧连接清理时间，计划初始按约 10 秒观察，并预留更长恢复时间。
- 建议自动重连开启后默认持续重试，直到用户关闭、进程退出或收到明确不可恢复错误；不能因固定的短超时再次自动拔盘。
- 初次人工 `auth` 的 open reject 与断线恢复阶段的 open reject 要区分，不能把恢复专用的重试语义泄漏到普通挂载失败路径。

当前实现已在同一条新 TCP 连接上验证：第一次 `SessionOpen` 返回 `ErrSessionOpenRejected` 后，客户端丢弃本次临时 auth grant，重新执行 `AuthStart/AuthFinish/SessionOpen/SessionDescribe`，而不是关闭连接或把逻辑盘置为终态。

实机验证已覆盖服务端停止、旧 session 清理和服务端恢复：PVE Win10 上的 `rust-cli` 在 Linux 公网服务端重启后保持进程和逻辑 target，客户端重新建立物理连接并完成认证、开盘和描述；恢复后读写继续成功。PVE 本地 whole server 验证还覆盖了停止服务端后直接执行 `exit` 的关闭竞态，确认不会因为旧网络 I/O 阻塞 BackendRust 清理。

### 3.6 迁移读写请求和响应语义（已完成首版，队列化仍待收束）

旧 `GatewayConnection` 的物理 pending 不跨连接复用；旧连接可以在内部以 `ConnectionInterrupted` 收束。但这个内部结果不能直接越过逻辑 session 返回到 rust-cli 的上层。

- `ReadAt` 保存 offset、length 和目标 buffer 的逻辑操作，恢复后在新 session 重发。
- `WriteAt` 保存 offset 和完全相同的 payload，恢复后在新 session 重发。
- 当前数据请求按分块发送时，已经明确收到成功响应的块不重复发送；断线时状态不确定的当前块重新发送。
- 同一逻辑盘需要有唯一的 I/O 顺序控制点，不能让恢复重发的旧写入被恢复后的新写入越过。
- 当前新请求通过同步 API 在 availability gate 上等待；缓存自身已有并发/容量边界。显式逻辑 I/O 有界等待队列、队列满背压和跨调用顺序控制仍是后续收束项。
- response 到达后必须通过 request correlation、generation 和 session binding 检查，旧连接的迟到 response 不能完成新连接的请求。
- 用户关闭时，等待队列和 in-flight 逻辑操作统一收到取消通知并收束。

无协议去重能力意味着客户端无法判断“服务端已经写成功但回应丢失”的情况。固定 offset 覆盖写重复提交同一 payload 在值上可接受；未来非幂等操作不能直接复用这套自动重试策略。这个限制必须写入 API 和测试，不得宣称实现了通用的 exactly-once。

### 3.7 收紧 BackendRust/rust-cli 的阻塞边界（已完成：代码、回归测试与实机验证）

虽然本阶段以 rust-cli 为实验宿主，但逻辑 session 进入等待后仍需检查 BackendRust 的锁边界：

- 获取 `Media` 或逻辑 session 的共享句柄后，释放 host/runtime 共享锁，再执行可能长期等待的网络 I/O。
- 写入路径拆成锁内提取必要状态、锁外执行网络操作、锁内提交结果或更新状态。
- `close/remove` 前先通知逻辑 session 进入 `Closing`，唤醒所有 blocked I/O，再执行 target 清理。
- 不允许为了保持“当前挂载”而让 `AkRemoveDisk`、shell 命令分发或本地心跳永久等待远端恢复。
- 先保证 rust-cli 普通命令、退出和 remove 不死锁，再扩大到 Tauri。

本轮修复了 `shutdown/remove` 的顺序：先关闭网络 session、唤醒并终止网络 I/O，再调用 BackendRust 删除 managed disk/target。PVE 实机上服务端停止且读写负载仍在运行时执行 `exit`，`rust-cli` 约 3.7 秒返回码 0；随后读写负载收到设备不可用并退出，未残留客户端、服务端、监听端口或测试 target。该结果证明进程级关闭边界已满足本阶段要求；重连 worker 的显式 `JoinHandle` 回收接口仍属于后续增强。

### 3.8 错误类型和诊断状态收束（首版已接入，详细观测仍需扩展）

- 将可恢复传输错误、暂时 open 冲突、协议终态、认证终态和用户取消分为明确类型。
- 重连状态至少可输出当前阶段、generation、尝试次数、最近错误类别、下次尝试时间、等待盘数量和挂起 I/O 数量。
- 记录 request 是否已发送、是否收到 response、是否因为断线而状态不确定；不得把凭据、payload、路径和文件内容写入普通日志。
- 复用现有 YDDR 的 network/transport/session/cache 快照能力；本阶段不另造第二套诊断格式。
- 断线和恢复期间的诊断记录不能阻塞连接 reader、reconnect worker 或 I/O gate。

### 3.9 补齐测试并归档文档（已完成本阶段验收）

自动化已完成：

- auth 参数解析单元测试，覆盖缺省值、显式开关、重复参数和非法值。
- 可控 TCP 测试服务，覆盖真实的 auth/open/describe 重跑、读请求恢复、同一新连接上的临时 open reject 和关闭唤醒。
- 共享 runtime、多逻辑盘复用、旧 generation 请求隔离以及 `reconnect=false` 清理策略测试。
- network-core 与 rust-cli 的自动化测试、格式检查和差异检查。

实机联调已完成：

- 在 PVE Win10 上完成本地 whole server 的服务停止、`exit` 关闭竞态和资源清理验证。
- 在 Linux server 公网路径上完成服务端停止、重启、重新 auth/open/describe 和真实读写恢复联调。
- 确认恢复期间逻辑盘和 target 保持存在；服务端恢复后新物理连接和新 session 能够接管数据路径。
- 确认同一轮恢复只建立一个 reconnect worker，恢复后的 `debug` 显示 `command_failures=0`、`protocol_failures=0`，读写负载分别完成 3000 个写块和 300000 个读块。
- 将本阶段的自动化、PVE 实机和 Linux 公网结果归档到 `docs/progress/2026-08-30.md`。

本首版仍明确不包含：显式逻辑 I/O 有界等待队列、队列满背压、跨调用顺序调度、`backend_id` 前后变化的独立诊断字段，以及 reconnect worker 的显式 `JoinHandle` 回收接口。这些是后续增强，不作为本 TODO 的遗留验收项。

## 4. 实现细节

### 4.1 当前对象边界

当前实现把对象职责收束为三层：

1. `GatewayConnection`：一次 TCP/TLS 物理生命周期，独占 socket、TLS 状态、reader、writer、heartbeat 和物理 pending。
2. `GatewayRuntime`：按 server URL 持有当前 connection、generation、重连 worker、停止通知和逻辑 session 集合。
3. `ReconnectSession`/逻辑网盘 session：持有恢复凭据、自动重连策略、预期元数据、availability gate、同步 I/O 等待计数和当前物理 session binding。

`SessionOpener`、`ConnectionAuthenticator`、`SessionDescriber` 仍然是协议业务操作的复用入口；重连代码没有重新编码 Auth、Open、Describe 的 frame/body。`DiskSession` 保留数据操作接口，自动重连路径通过 `ReconnectSession` 承接可替换 binding。

### 4.2 状态变更和绑定替换

物理 binding 替换要遵循以下原子边界：

- 先在逻辑 session 内锁定恢复阶段，并由 runtime 分配重连 generation。
- 锁外完成 connect、auth、open、describe 以及元数据校验。
- 锁内一次性写入新 connection、新 session_id 和新 generation，清理旧 binding 的可用标志；同一 runtime 的其他 session 不复用该旧 binding。
- 释放锁后通知等待者。
- 任何等待者唤醒后重新读取当前 binding，不缓存旧 `Arc<GatewayConnection>` 作为永久来源。

若任一步失败，临时错误保留逻辑 session 的 suspended 状态并进入下一次退避；明确终态错误转为 terminal，并由 rust-cli host 执行原有清理路径。

### 4.3 连接共享和 mixed policy

一个 server URL 可能同时挂载多个盘，且 `reconnect` 参数可以不同。物理连接断开对所有盘都可见，但逻辑策略不能简单按 connection 统一：

- `reconnect=true`：保留逻辑盘并进入恢复。
- `reconnect=false`：沿用现有失效和清理策略。
- runtime 仍可以为自动重连盘建立新物理连接；非重连盘的清理不得关闭这个新连接。
- 若没有任何自动重连盘，runtime 不应额外启动长期 reconnect worker。
- 若同一 server 的自动重连盘恢复成功，而其他盘终止，连接仍按剩余逻辑盘的状态继续复用。

### 4.4 恢复重试和关闭

设计上每次重试至少需要记录：

- attempt 编号；
- connect/auth/open/describe 当前阶段；
- 首次失败时间和最近失败时间；
- typed error 类别；
- 退避时间和下次唤醒时间；
- 当前逻辑盘数量和挂起操作数量。

当前实现使用有限上限的指数退避，并由条件变量同时承担退避等待和关闭唤醒；连接建立和控制请求自身有超时。`close`、`remove`、进程退出和显式取消拥有更高优先级，会唤醒 gate、阻止新建连接，并让 worker 在当前有界网络操作结束后退出。PVE 实机已确认进程级关闭边界满足要求：服务端断开且存在读写负载时执行 `exit`，客户端约 3.7 秒退出并清理资源。当前 worker 没有暴露显式可 `join` 的句柄，属于后续增强；本阶段以通知加有界网络操作完成收束，不把该增强误记为已实现。

### 4.5 metadata 校验策略

`SessionDescribe` 成功后至少校验：

- `disk_size_bytes` 必须与原挂载一致；
- `read_only` 必须与原挂载一致；
- `backend_id` 不作为跨 storer 重启的硬恢复条件；变化必须有明确策略，不能误当成同一对象的稳定永久 ID。

协议文档说明 `backend_id` 不承诺跨 storer 重启稳定，因此当前首版只硬校验 `disk_size_bytes` 和 `read_only`，允许 `backend_id` 变化以避免把服务实例身份变化误判为磁盘终态。初次挂载时 `backend_id` 仍用于现有重复 backend 检查；恢复阶段尚未把前后值写入独立诊断字段。实机联调已证明允许服务端实例身份变化不会阻断恢复，但前后值的变化计数和定长诊断记录仍属于后续增强。

### 4.6 与现有网络 I/O 模型的关系

- 继续复用 `network-core` 现有 transport、非阻塞 socket、mio readiness、TLS I/O pump、urgent control 和单一 physical writer。
- 重连 supervisor 不直接抢占 socket；所有 socket/TLS 读写仍由物理 connection 的唯一 I/O owner 推进。
- 当前 frame 发送不可中断，控制帧优先级和帧完整性规则保持不变。
- reconnect 只是创建新的物理 connection 和重新运行协议业务流程，不通过跨 connection 复制旧 frame 或旧 request ID 状态来“续传”。
- heartbeat 只证明当前物理 connection 存活；逻辑盘是否恢复以 auth/open/describe 和 binding 替换完成为准。

## 5. 问题约束

### 5.1 协议和服务端约束

- 不修改 client-gateway 协议定义，不新增恢复 opcode、resume token、幂等写 ID 或服务端去重表。
- 新连接必须重新 auth 和 open；旧 auth_id、旧 session_id、旧 challenge token 不能跨连接使用。
- 服务端可能在旧连接断开后延迟清理 session，恢复阶段必须容忍短期 open reject。
- 服务端重启后 backend/session 生命周期可能变化，不能把“端口可连通”直接等同于“原盘可恢复”。
- 测试应尽量直接终止并重启 linux_server 上的服务端进程，区分网络断开、服务进程退出和服务端重新提供能力三类时刻。

### 5.2 数据正确性约束

- TCP 断开只说明传输链路断开，不说明最后一个 write 是否已在服务端落盘。
- 固定 offset 的同 payload `WriteAt` 可以作为当前阶段的可接受重试前提，但不能承诺 exactly-once。
- `ReadAt` 恢复后重新读取可能看到恢复期间服务端已经发生的合法数据变化；这不是协议错误，需要在测试中明确记录。
- 非幂等操作、追加操作、依赖服务端一次性副作用的命令暂不允许进入自动重试队列。
- 已经确认成功的分块不得无条件重发；状态不确定的分块才允许按恢复策略重试。

### 5.3 生命周期约束

- 自动重连只对显式启用的逻辑网盘生效，默认关闭。
- 用户 close/remove/exit 优先级高于任何重连动作。
- 断线期间不能删除 target，也不能把挂起的 I/O 转换为普通失败后再由上层猜测是否重试。
- 终态清理必须有界；重连无限等待不等于关闭无限等待。
- 不允许通过 `thread::sleep`、无界 join 或持锁等待来实现恢复流程。

### 5.4 凭据、隐私和资源约束

- 领盘码、proof、challenge token、disk secret 和业务 payload 不进入重连状态输出、YDDR 普通事件或错误字符串。
- 每个等待队列、重试任务和旧连接资源都必须有明确上限和释放路径。
- 一个 server URL 只能有一个重连 supervisor，避免多个逻辑盘重复建立 storm。
- 多盘恢复要有明确公平性，单盘长时间 open retry 不能饿死其他盘的恢复和关闭。
- 诊断记录失败、队列满或符号化失败不能反向导致业务连接终止。

### 5.5 当前阶段范围约束

- 本阶段只先实现和验证 rust-cli，Tauri 不纳入首轮代码变更。
- 本阶段不修改 KMDF/驱动；驱动侧只通过现有行为确认 target 在网络恢复期间没有被错误删除。
- 本阶段不引入服务端协议兼容分支，不为旧客户端维护第二套 reconnect 逻辑。
- 本阶段的实验服务端可以直接使用现有 gateway/whole 组合，重点是观察客户端重新 auth/open 是否成立。

## 6. 开发原则

本节严格对应 [docs/development/development-principles.md](../development/development-principles.md)，并结合本 TODO 的网络恢复场景展开；异步循环、重试 worker、队列和关闭收束同时遵守 [运行时结构约定](../development/runtime-structure.md)。

### 6.1 极简核心原则

- 先完成一条最小闭环：`reconnect=true`、断线、重新 auth/open/describe、一个读或固定偏移写恢复、用户 close 可退出。
- 不提前实现 Tauri UI 状态、跨版本协议、服务端去重、复杂恢复策略和多级 QoS。
- 复用现有 `GatewayConnection`、Authenticator、Opener、Describer、Transport 和 `NetworkMedia` 数据路径；只有真实边界不能承载时才增加抽象。
- 同一能力只保留一条生产实现，实验代码也不能复制一套协议编码器或第二套 socket owner。

### 6.2 激进更新原则和删除优先原则

- 逻辑 session 新边界成立后，删除旧的“断线即 mark terminal”在自动重连路径上的分支，不在外面长期包一层兼容补丁。
- 原有非自动重连路径如果仍有真实产品意义可以保留，但必须由明确策略字段选择，不能让同一 session 同时走两套隐式行为。
- 发现旧 connection lifecycle 阻碍替换时，直接收束为物理 connection + 逻辑 runtime，不在旧对象上叠加大量 generation 特判。
- 测试证明旧 helper、旧 callback 或旧缓存状态不再需要后立即删除，避免形成永久双轨。

### 6.3 单一真实来源原则

- 逻辑网盘状态、自动重连策略、恢复凭据和当前物理 binding 各自只有一个 owner。
- connection generation 只有 `GatewayRuntime` 负责分配和推进；业务层不自行维护副本。
- request correlation、物理 pending 和逻辑 I/O 状态不能由多个 map 各自判断最终结果。
- Tauri 后续接入时读取 network-core 的状态，不在 Tauri 再复制一份“是否在线/是否重连中”的决策状态。

### 6.4 边界闸口原则

- auth 参数在 shell parser 唯一入口校验。
- 网络错误在 network-core 唯一入口分类；host 和 media 不通过字符串猜测可恢复性。
- 断线进入 suspended、恢复成功替换 binding、终态清理和 close 取消各自只有明确状态闸口。
- metadata 在 `SessionDescribe` 完成后集中校验，不能在多个业务层重复解释 backend 身份。
- I/O 是否允许发送、是否进入等待队列、是否可以重放由逻辑 session 的 gate/scheduler 统一决定。

### 6.5 结构重构与层次依赖原则

- `network-core` 负责 transport、physical connection、logical runtime、恢复和协议业务操作；不反向依赖 rust-cli shell 或 Tauri UI。
- `rust-cli` 负责命令解析、挂载策略传入、实验状态展示和 host 生命周期；不复制 connect/auth/open/describe 实现。
- 后续 `tauri-client` 只负责把用户配置映射到逻辑 session，并消费状态；不在 Tauri 重写恢复 worker。
- 稳定前缀的新增类型和文件按组件目录组织，避免继续平铺大型 `xxx_*` 文件。
- 任何阻塞 socket、网络重试、磁盘操作、外部 callback 都不得放在共享状态锁内。

### 6.6 测试覆盖原则

- 测试优先覆盖断线边界、旧 generation 迟到事件、open 冲突重试、读写重放、队列满、关闭竞态和多盘混合策略。
- 使用可控 TCP 服务、barrier、事件和明确的 I/O hook，不用随机 sleep 作为唯一时序证明。
- 同时验证自动重连开启和关闭两条策略，防止默认行为回归。
- 每个测试保护一个真实契约：盘是否保留、I/O 是否挂起、恢复后是否完成、终态是否清理、关闭是否有界。
- 需要执行 Rust 单元测试、集成测试、格式检查、关键路径并发/race 等价验证和实际多机联调，不能只通过 parser 测试宣称完成。

### 6.7 文档跟随实现原则

- 状态机、错误分类、重试边界、凭据生命周期、I/O 幂等限制和测试结果必须同步到正式 rust-cli/network 文档。
- 本 TODO 只保留未完成工作；子任务完成后写入 `docs/progress/YYYY-MM-DD.md`，再从 TODO 中收束。
- 如果实现与本文档或现有正式文档冲突，先更新唯一正确口径，再继续代码工作。

## 7. 测试和联调说明

### 7.1 自动化与 PVE 本地 server 验证顺序

1. 先运行 auth 参数解析测试，覆盖缺省 `reconnect=false`、显式 true/false、重复参数、非法值、未知参数和旧位置参数兼容。
2. 单元测试和纯内存状态机测试可以在本机执行；涉及真实 socket 的“本地 server 验证”必须在 `pve-2500k-scnc-vm_win10` 上进行，由 PVE 上的 rust-cli 连接同一 PVE 主机上的可控 TCP server。本机不作为该验证的 server，只负责构建、分发和必要的结果回收。
3. 在 PVE 本地可控 TCP server 上验证首次 `connect/auth/open/describe`，并确认测试使用的是与生产相同的 `network-core` transport 和 TCP 模型。
4. 在请求已发出但回应未返回、请求尚未发送、heartbeat 进行中、数据读写进行中等窗口主动断开 PVE 本地 server。
5. 验证自动重连盘进入 suspended/reconnecting，旧请求不立即向上层失败，新请求进入有界等待。
6. 重新提供 PVE 本地 server 后验证客户端创建新物理连接，重新执行 AuthStart/AuthFinish/SessionOpen/SessionDescribe，并使用新 session_id 完成读写。
7. 注入旧连接迟到回应和旧 disconnect callback，确认不会改变新 generation。
8. 验证服务端长期不可用时 retry worker 不忙循环；用户执行 close/exit 时所有等待和 worker 有界退出。
9. 使用 `reconnect=false` 重复相同断线场景，确认仍保持旧的失效/清理行为。

### 7.2 服务端和 pve 实机联调拓扑

本轮按 [联调环境说明](../development/joint-debugging-environment.md) 执行：

```text
pve-2500k-scnc-vm_win10
  rust-cli 客户端、实际读写和断线观察
          |
          | sxjc1.staticplant.top:10711-10719
          |
linux_server-root
  gateway/whole 服务端，直接停止并重启服务进程
```

约束：

- `linux_server-root` 使用现有 MCP，服务端长期运行必须使用交互式终端，不能用一次性 `execute_bash` 启动后任其失去终端上下文。
- 服务器监听 `0.0.0.0`，从可用的 `10711` 到 `10719` 中选择实际空闲端口；`10710` 固定为 Linux MCP，不得占用。
- 服务端直接在 Linux 主机现有工作目录运行，不增加 Docker 层命令；工作目录以联调时探查结果为准。
- `pve-2500k-scnc-vm_win10` 通过 `http://sxjc1.staticplant.top:11000/` 获取本机最新构建产物；下载后逐文件校验 SHA-256。
- 不能使用旧的 `rust-cli.exe`、旧依赖 DLL 或旧脚本替代当前构建。产物版本、文件大小和 hash 不一致时先重新分发，不开始测试。
- PVE 的 shell 环境按照联调文档先确认 Conda 环境为 `conda 0`，不要直接修改 base。

### 7.3 首次挂载和断线操作

建议先完成 PVE 本地 server 验证，再执行 Linux 公网 server 联调。两者都使用 PVE 上的 rust-cli 客户端；区别只在 server 位置和网络路径。

PVE 本地 server 验证：

1. 在 PVE 上使用交互式终端启动可控 TCP server，客户端连接 PVE 本机地址；不得把本机开发机作为该阶段的 server。
2. 启动 PVE 上的 rust-cli，完成 `auth`、`open`、`describe` 和短读写。
3. 在可控 TCP server 的请求、回应、heartbeat 和数据读写窗口主动断线，验证状态挂起、重连和 I/O 恢复。
4. 完成恢复、关闭和资源清理后，再进入 Linux 公网 server 验证。

Linux 公网 server 验证：

1. 本机构建 release `rust-cli`，记录提交号、构建时间、产物大小和 SHA-256。
2. 将完整运行所需的 `rust-cli.exe`、必要 DLL、配置/脚本和版本校验信息放入本机桌面分发目录。
3. 在 PVE 上下载并校验产物，启动交互式 rust-cli。
4. 在 `linux_server-root` 交互终端启动 gateway/whole，绑定所选 `0.0.0.0:1071x` 端口。
5. 使用真实服务器地址和领盘码执行：

   ```text
   auth zydn://sxjc1.staticplant.top:1071x <claim_code> reconnect=true
   ```

   若需要固定 target 或关闭缓存，在同一条命令中显式增加 `target=<id>` 或 `cache=<true|false>`；不通过额外命令改变本次 auth 的重连策略。

6. 通过 `ls`、`stats`、`debug` 和现有挂载信息确认 target 已创建、session 已打开、缓存策略和 `reconnect=true` 已生效。
7. 先做一轮短读写，确认正常数据路径与恢复改造之前一致。
8. 在持续读写或至少存在一个挂起请求时，使用交互终端停止 Linux 服务端进程；记录服务端停止时间、客户端发现时间和客户端状态。
9. 观察 PVE 上 rust-cli：进程不能退出，自动重连盘不能被清理，状态应进入 suspended/reconnecting，新的读写应等待而不是直接失败。
10. 重新用交互终端启动同一服务端端口，等待客户端完成新连接、auth、open、describe 和 binding 替换。
11. 确认挂起读写最终按约定完成，恢复后的新读写可用，target 仍然存在，并记录恢复耗时、attempt 次数和是否经历旧 session open reject。
12. 最后执行 `close`、移除 target 和 `exit`，确认没有遗留 rust-cli、服务端或 reconnect worker。

### 7.4 必须覆盖的失败场景

- 自动重连关闭时，断线仍按旧逻辑失效，作为回归对照。
- 服务端一直不重启，客户端持续退避且不忙循环；用户退出时立即收束。
- 服务端在旧 session 清理窗口内重启，`SessionOpen` 暂时 reject 后最终恢复。
- AuthStart/AuthFinish 被明确拒绝，不能无限重试并保持错误网盘。
- SessionDescribe 返回容量或只读属性不一致，必须终止对应逻辑盘恢复。
- backend 身份变化时记录完整上下文并按明确策略处理，不能静默继续。
- 断线恰好发生在 read response、write response、heartbeat response 和 close notice 边界。
- 多个网盘共享同一 server URL 时，自动重连盘和非自动重连盘按各自策略处理。
- 用户在 reconnecting、open retry、I/O wait 中执行 `close` 或 `exit`，不能死锁、挂起或重新创建连接。

### 7.5 结果记录和验收标准

每轮实机测试至少保存：

- 客户端构建提交号、产物 SHA-256 和分发路径；
- 服务端启动/停止/重启时间、端口和进程终端；
- auth/open/describe 的阶段结果和 session_id 变化；
- connection generation、断线原因、恢复尝试次数、退避和总恢复耗时；
- 断线期间的逻辑盘状态、挂起 I/O 数量、最老等待时长和最终结果；
- 读写 offset/length、已确认块与重试块的计数，不记录业务 payload；
- YDDR 或 rust-cli debug 中的 connection、heartbeat、pending、队列、logical session 和 close 收束信息；
- 服务端对应时刻的日志和 session 生命周期信息。

本阶段通过的最低标准：

- `reconnect=true` 的 rust-cli 网盘在服务端短暂停止并重新启动后，进程和 target 不被错误清理。
- 连接恢复必须重新完成 auth、open、describe，旧 session_id 不被继续使用。
- 断线期间未完成 I/O 不立即失败，恢复后读和固定偏移写能够按规则完成；取消/退出始终有界。
- 恢复阶段不出现 busy loop、重复 reconnect worker、旧 generation 串线、全局锁死或资源泄漏。
- `reconnect=false` 的既有行为保持不变。
- 自动化测试和 PVE/Linux 实机联调结果都已记录；在完成这些证据前，不宣称断线重连工作完成，也不把本阶段直接推广到 Tauri。
