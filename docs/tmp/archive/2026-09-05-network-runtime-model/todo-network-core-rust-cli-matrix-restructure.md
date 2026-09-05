# network-core 与 rust-cli 连接/会话矩阵重构 TODO

本文档记录下一阶段的实现工作：以 `network-core` 为唯一网络运行时内核，重构当前“连接包含多个 session”的生命周期模型，并让 `rust-cli` 迁移为只提供 stdio 控制和输出的最小宿主。

本文档基于 [网络连接与会话矩阵架构草案](./network-connection-session-matrix-draft.md)，是实现 TODO，不表示其中内容已经完成。当前正式实现事实仍以代码和正式项目文档为准；本 TODO 完成后必须同步更新正式文档，并删除已经被替代的旧口径。

本阶段只覆盖 `network-core` 与 `windows/rust-cli` 的模型重构和验证。`tauri-client` 不在本阶段复制 rust-cli 代码或另起一套网络模型；如果公共 API 发生变化，Tauri 只做必要的编译适配和契约校验，完整的 Tauri 状态/UI 迁移作为后续阶段执行。

## 1. 目标要求

### 1.1 建立唯一的连接/会话矩阵模型

当前系统需要从以下关系迁移：

```text
一个 GatewayRuntime
  -> 一个物理连接
  -> 多个 DiskSession
```

迁移为：

```text
Endpoint
  -> ConnectionManager
  -> 一个当前物理连接 generation
  -> 多个独立 LogicalSession
  -> 由 BindingCoordinator 建立临时绑定
```

目标模型必须明确区分四类事实：

- 磁盘配置事实：本地逻辑盘、服务器地址、远端磁盘身份、认证材料、自动挂载和缓存配置。
- 物理连接事实：规范化 endpoint、TCP/TLS、当前 generation、连接尝试、心跳、发送/接收 worker 和连接级故障。
- 逻辑会话事实：该逻辑盘是否期望打开、认证/开盘阶段、待处理 I/O、取消状态和会话级终态。
- 临时映射事实：逻辑 session 当前绑定到哪一代物理连接、哪个 wire `session_id` 以及当前 binding 是否仍有效。

一个事实只能有一个最终持有者，不能让 `rust-cli`、Tauri 和 `network-core` 各自维护一份互相同步的连接或 session 状态。

### 1.2 让物理连接生命周期独立于逻辑会话

物理连接断开时必须满足：

- 只使当前 generation 和对应的临时 binding 失效。
- 不因为 TCP 断开直接删除逻辑网盘配置。
- 不因为连接替换直接销毁仍允许恢复的 `LogicalSession`。
- 不因为同一 endpoint 下一个 session 的终态错误而关闭其他 session 的连接。
- 旧连接的 reader、heartbeat、writer、pending response 和通知不能作用到新 generation。

物理连接重建时必须满足：

- 产生新的 connection generation。
- 重新执行 `AuthStart -> AuthFinish -> SessionOpen -> SessionDescribe`。
- 不复用旧连接的 TLS 状态、旧 `auth_id`、旧 wire `session_id` 或旧请求上下文。
- 重新建立 binding 后再唤醒可以恢复的 I/O。

### 1.3 保持逻辑磁盘和业务 I/O 的连续性

对启用自动重连的逻辑盘：

- 可恢复的 TCP/TLS/heartbeat/通信故障不能直接把逻辑盘变为 invalid。
- 已挂载的 Backend target 和 `NetworkMedia` 必须继续存在。
- 尚未完成的读写必须进入等待或恢复路径，不能因为物理连接短暂消失立即返回普通网络失败。
- 断线期间新到达的读写必须经过同一个 availability gate，不能绕过逻辑 session 使用旧连接。
- 连接恢复后，读写按明确的可重试语义继续执行。
- 用户主动 close、拔出、删除和进程退出必须能够打断所有等待，不能被重连流程重新复活。

本阶段不宣称跨连接写入具备通用 exactly-once 语义。没有协议级请求 ID、服务端去重和提交确认以前，固定 offset 覆盖写只能按当前项目已有的可恢复语义进行验证。

### 1.4 让 rust-cli 成为可靠的 stdio 验证宿主

`rust-cli` 需要满足以下宿主边界：

- 交互控制始终通过 stdin/stdout 完成。
- 可以保留现有 `yumedisk://` 启动参数和单实例投递能力。
- 不引入 HTTP、GUI、Tauri command、额外 IPC 或第二套控制平面。
- 不自行复制 protocol、transport、连接池、重连 worker 或 session 状态机。
- stdio 命令只提交运行时意图、等待明确结果并打印稳定状态。
- 详细状态和异步事件可以持续打印，方便人工联调和脚本采集。

`rust-cli` 的“特殊测试能力”只能是控制参数或测试支持入口，例如：

```text
auth <server_url> <claim_code> [target=<id>|<id>] [cache=<true|false>] [reconnect=<true|false>]
state
rescan
close <id>
exit
```

这些参数不能切换到另一套网络内核，只能配置或驱动同一个 `network-core` runtime。

### 1.5 支持同一 endpoint 下不同会话策略

同一个 `server_url` 下可能同时存在多个逻辑盘，且策略不同：

```text
server_url A
  ├─ session 1: reconnect=true
  └─ session 2: reconnect=false
```

必须保证：

- endpoint 只创建一个物理连接管理者和一个当前连接 worker。
- `reconnect=true` 的 session 可以推动 endpoint 进入自动恢复。
- `reconnect=false` 的 session 不得关闭或破坏其他 session 使用的 endpoint。
- 每个 session 独立决定是否重新执行 attach、是否保留逻辑 target、是否进入终态。
- 一个 session 的认证失败、metadata 不一致或主动关闭不能无依据地影响同 endpoint 的其他 session。

### 1.6 保持协议和服务端边界不变

本阶段不得修改：

- wire protocol 的帧格式、命令码、字段布局和状态码。
- server/gateway/storer 的恢复握手。
- 现有 `AuthStart/AuthFinish/SessionOpen/SessionDescribe` 语义。
- 现有读写请求的数据面协议。

目标是修正客户端内部的生命周期、调度和状态归属，而不是用协议修改掩盖客户端模型问题。

### 1.7 形成可以推广给 tauri-client 的核心 API

本阶段虽然先验证 `rust-cli`，但 `network-core` 的最终公共边界必须能够被 Tauri 使用：

- Tauri 不需要复制 rust-cli 的 host 逻辑。
- Tauri 可以订阅连接、session、binding 和 I/O 状态事件。
- Tauri 可以读取统一快照，而不从多个对象拼接推断 reconnecting。
- Tauri 后续可以把持久化配置映射为 `DesiredSession`。
- Tauri 后续可以把磁盘卡片和 Backend target 映射到逻辑 session，而不是物理 connection。

本阶段不要求立即完成 Tauri UI 改造，但不得设计出只能被 stdio 使用的临时核心。

## 2. 当前现状

### 2.1 当前 network-core 已有的能力

当前 `windows/network-core` 已经提供以下基础模块：

- `gateway_connection.rs`
  - 持有 transport、pending request、接收循环、heartbeat 和连接生命周期。
  - 提供连接、关闭、请求发送、通知和诊断相关能力。
  - 当前单个 `GatewayConnection` 仍然是一条物理连接生命周期。
- `reconnectable_session.rs`
  - 已有 `GatewayRuntime`、`ReconnectSession`、`SessionBinding` 和 generation 相关状态。
  - 已实现部分自动重连、退避、重新认证、重新开盘和 availability 等基础行为。
  - runtime 当前仍登记多个 session，并在连接恢复时参与遍历和恢复。
- `disk_session.rs`
  - 对外提供读写、session 状态、availability、自动重连状态和诊断快照。
  - 既承接逻辑 session 语义，又暴露了部分当前物理绑定和 runtime 关系。
- `connection_authenticator.rs`
  - 提供 `AuthGrant`、`AuthCredentials` 和认证流程。
  - 已区分一次性当前连接认证结果与可用于重连的最小认证材料。
- `session_opener.rs`、`session_describer.rs`
  - 提供 `SessionOpen` 和 `SessionDescribe`。
  - 已有 session unavailable、metadata 和协议错误映射。
- `transport_client.rs` 及其 I/O driver
  - 提供 socket、TLS/明文 transport 和底层帧收发。
  - 物理连接收束时会失败 pending，不能直接作为跨 generation 的请求容器。

这些能力说明重连的底层基础已经存在，但现在的边界仍是“在原有 connection/session 关系上增加 reconnect”。本阶段要把它收束为统一矩阵，而不是继续在现有关系外侧增加更多判断。

### 2.2 当前 GatewayConnection 的职责混合

`GatewayConnection` 当前同时承载：

- 物理 transport。
- 当前连接上的请求 ID 和 pending response。
- 当前连接的 auth grant 和 active wire session 集合。
- receive loop、heartbeat loop 和 notice handler。
- control lane 互斥。
- 断开时的 pending 失败和生命周期重置。

其中“当前连接的 wire session 集合”属于物理 generation 事实，而“某个逻辑盘是否仍然期望打开”属于 session 事实。两者现在通过 runtime/session 结构间接关联，后续必须明确拆开。

### 2.3 当前 GatewayRuntime 的职责混合

进入本 TODO 前，`GatewayRuntime` 主要按 `server_url` 复用，并曾持有：

- 当前 `GatewayConnection`。
- 当前物理 binding 和 generation。
- connection reconnect phase、attempt count 和 closing 状态。
- control lane。
- `ReconnectSession` 的弱引用注册表。
- 断开、notice、terminal 和诊断回调。
- 连接恢复 worker。

这正是本 TODO 要消除的旧边界：连接 manager、session registry 和 binding coordinator 不能继续由同一个 runtime 直接包含。实现完成后，session 注册表和恢复 worker 已移动到 endpoint 级 `ReconnectCoordinator`；`GatewayRuntime` 仅通过弱引用接收/转发协调事件，不再保存 logical session 列表。

### 2.4 当前 DiskSession 的职责边界

当前 `DiskSession` 对外表现为逻辑盘会话句柄，但内部可能持有：

- 当前 connection。
- 当前 wire `session_id`。
- 自动重连对象。
- runtime 引用。
- availability gate。
- session close、terminal 和 reconnect 状态。

后续需要把它明确拆成两部分：

```text
LogicalSessionHandle
  -> 稳定逻辑身份、期望状态、I/O 和取消

SessionBinding
  -> 当前 generation、当前 connection、当前 wire session_id
```

`DiskSession` 是否继续作为兼容的对外命名，需要结合迁移范围决定；但内部不能继续把逻辑 session 和物理 binding 当成同一个生命周期。

### 2.5 当前 rust-cli 的宿主结构

进入本 TODO 前，`windows/rust-cli/src/cli/host.rs` 仍维护：

- 按 `server_url` 索引的 `GatewayConnection`。
- 按 `server_url` 索引的 `GatewayRuntime`。
- 挂载网络盘列表和 target 信息。
- 网络盘的 `DiskSession`、metadata、cache 和 reconnect 配置。
- connection acquire、复用、cleanup 和 session close 的业务判断。

旧网络挂载流程大致为：

```text
acquire_connection(server_url)
  -> 取得 runtime
  -> runtime.run_control
  -> auth
  -> open
  -> describe
  -> DiskSession::new 或 new_with_auto_reconnect_in_runtime
  -> NetworkMedia::bind
  -> BackendRust::create_managed_disk
```

这条流程的用户可见 `auth` 命令语义继续保留，但实现已经迁移到 `NetworkRuntime::open_session`；`CliHost` 不再直接执行 auth/open/describe，也不再维护第二套 connection、runtime、matrix 或 reconnect 状态。

### 2.6 当前 rust-cli 的 stdio 和协议启动边界

当前 shell 已支持稳定的 stdin 命令解析和 stdout 输出，`auth` 已支持：

```text
auth <server_url> <claim_code> [target=<id>|<id>] [cache=<true|false>] [reconnect=<true|false>]
```

当前 `rust-cli` 也已有 `yumedisk://` 单实例启动链：

- 首进程成为主实例并进入 shell。
- 后续进程将协议 URI 投递给主实例后退出。
- 协议入口只负责解析和导入材料，不应直接成为网络核心的一部分。

这部分宿主边界应保留。`yumedisk://` 应继续在 startup 层转换为 CLI 意图或内部事件，不应把单实例、命名管道和 URL 解析下沉到 `network-core`。

### 2.7 当前 tauri-client 的独立编排

Tauri 当前另外存在：

- `state/network_client/connection_pool.rs`。
- `state/network_client/opened_sessions.rs`。
- `state/network_client/pending_events.rs`。
- `network/runtime_flow`、rescan、event reconciler 和 gateway ops。
- Tauri 自己的 disk runtime、UI 快照和重连状态映射。

这些结构不能复制进 rust-cli。它们反过来说明 `network-core` 需要提供足够通用的连接/session/binding API，后续才能删除 Tauri 中与核心重复的网络生命周期判断。

本阶段不把 Tauri 的 UI 状态、持久化配置和工作流直接搬到 `network-core`；只收下真正通用的连接、session、binding、事件和 I/O 能力。

### 2.8 当前文档与代码存在的范围口径问题

`windows/rust-cli/AGENTS.md` 中仍有“当前只实现 denseMem、不引入网络盘”的历史性描述，但实际代码和项目文档已经包含网络盘、YDDR、协议启动和自动重连能力。

进入实现阶段时必须同步处理这一矛盾：

- 不能把过时的范围描述继续当成代码边界依据。
- 需要更新 rust-cli 作用域文档，使其准确表达“最小 BackendRust 宿主 + stdio 网络联调宿主”的当前职责。
- 不能为了暂时通过文档检查而保留与实际实现相冲突的双重口径。

### 2.9 当前已确认的外部约束

- 服务端和协议本阶段不改。
- `backend_id` 不承诺跨服务端/storer 重启稳定；恢复时不能只因它变化就把逻辑盘置为 invalid。
- 稳定 metadata 至少包括远端盘身份、容量和只读属性；这些字段不一致才进入明确的 session 终态。
- 同一 `server_url` 可以存在多个逻辑盘，且 rust-cli 允许不同盘使用不同 reconnect 策略。
- rust-cli 是 stdio 交互程序，不引入 UI 作为实验前提。

## 3. 工作内容

### 3.1 整理 network-core 的公共模型和模块边界

先建立以下最小公共概念，名称可以结合现有代码调整，但语义不能混淆：

```text
EndpointKey
ConnectionManager
PhysicalConnection
ConnectionGeneration
ConnectionAttemptId
LogicalSessionId
LogicalSession
SessionBinding
BindingCoordinator
SessionRevision
NetworkRuntimeEvent
NetworkRuntimeSnapshot
```

职责要求：

| 概念 | 唯一职责 |
| --- | --- |
| `EndpointKey` | 规范化并唯一标识连接复用边界 |
| `ConnectionManager` | 管理 endpoint、物理连接、generation、重连尝试和连接 worker |
| `PhysicalConnection` | 承载单个 generation 的 transport、pending、heartbeat、notice 和控制队列 |
| `LogicalSession` | 持有稳定逻辑会话、认证材料、期望状态、I/O 和取消语义 |
| `SessionBinding` | 描述逻辑 session 当前绑定的 generation 和 wire session |
| `BindingCoordinator` | 接收连接事件，为逻辑 session 安排 attach，并收束迟到结果 |
| `SessionRevision` | 让 close、删除、策略更新和迟到 attach 结果互相隔离 |
| `NetworkRuntimeEvent` | 以 generation/revision 标记跨层消息 |
| `NetworkRuntimeSnapshot` | 为 CLI/Tauri 提供统一的只读状态视图 |

不能让 `ConnectionManager` 直接决定某块盘是否 invalid，也不能让 `LogicalSession` 自己创建 socket 或重连 worker。

### 3.2 收束 endpoint 的唯一连接闸口

所有创建、添加、导入、重扫和自动重连请求都必须经过同一个 endpoint 入口：

```text
ensure_connection(endpoint, demand)
```

该入口负责：

- 规范化 endpoint key。
- 查询当前状态。
- 若已 `Online`，直接返回当前 generation。
- 若已有 `Connecting/OneShotReconnecting/AutoReconnecting`，合并需求，不新建 worker。
- 若 `Offline`，按需求创建一次连接尝试。
- 若 `Closing`，拒绝新的需求。
- 为重连模式、观察者和等待者建立明确的任务句柄。

一个 endpoint 在任意时刻最多有一个物理连接推进者。自动重连和单次重连只是同一推进者上的策略状态，不能产生两个 worker。

### 3.3 将 generation 作为所有物理事件的强制字段

所有可能影响状态的物理连接事件必须带：

- `endpoint`。
- `generation`，如果事件来自现有连接。
- `attempt_id`，如果事件来自连接尝试。
- 需要时带 `connection_handle` 或内部实例标识。

至少覆盖：

- `ConnectionOnline`。
- `ConnectionOffline`。
- `ConnectionRecovering`。
- `ConnectionClosing`。
- heartbeat timeout。
- receive loop exit。
- writer/transport error。
- session notice。
- response dispatch。

收束规则：

- 旧 generation 的 disconnect 不能清除新 generation。
- 旧 generation 的 response 不能完成新 binding 的请求。
- 旧 generation 的 notice 不能关闭新 generation 的逻辑 session。
- 旧 attempt 的失败不能覆盖后续 attempt 已经建立的连接。

### 3.4 拆分 logical session 和 binding

逻辑 session 至少保存：

- `logical_session_id`。
- endpoint key。
- 远端 disk ID。
- 可重连认证材料。
- 稳定 metadata 预期。
- `DesiredState::Open/Closed`。
- reconnect 策略。
- session revision。
- 当前会话阶段。
- availability gate 和待处理 I/O。
- 主动取消和 terminal 原因。

binding 只保存：

- endpoint key。
- connection generation。
- 当前物理 connection 句柄。
- 当前 wire `session_id`。
- binding 建立时间或序列号。
- binding 是否仍有效。

断线时只清理 binding；close、delete 或明确终态时才收束 logical session。禁止把旧 binding 中的 `session_id` 写回逻辑 session 的永久身份。

### 3.5 把 attach 流程放到 BindingCoordinator

attach 的唯一流程为：

```text
ConnectionOnline(endpoint, generation)
  -> 查找 endpoint 下 DesiredState::Open 且无当前 binding 的 logical session
  -> 为每个 session 创建带 revision/generation 的 attach task
  -> 进入该 endpoint 的 control lane
  -> AuthStart/AuthFinish
  -> SessionOpen
  -> SessionDescribe
  -> 校验稳定 metadata
  -> 原子发布 SessionBinding
  -> 唤醒 availability gate 和待处理 I/O
```

如果 session 在 endpoint online 后才被创建：

- endpoint 已在线时立即提交 attach。
- endpoint 未在线时进入 `WaitingConnection`。
- endpoint 正在重连时加入当前 attempt，不重复创建连接。

不能在 connection 不存在时提前提交一个必然失败的 `auth/open` 任务。

### 3.6 保留协议控制帧的互斥语义

连接和 session 解耦不等于控制操作可以无条件并行。以下约束必须保留：

- 同一 endpoint 的 `AuthStart/AuthFinish` 继续遵守当前认证互斥。
- `SessionOpen` 与认证流程的协议互斥继续由 control lane 收束。
- `SessionDescribe` 必须在对应 `SessionOpen` 成功后执行。
- 同一逻辑 session 不允许同时存在两个 attach task。
- 不同 endpoint 可以并行 attach。
- 同一 endpoint 的多个 session 可以独立完成，但共享协议要求的 control lane。
- 数据 lane 不得绕过 connection generation 校验。

控制 lane 只负责协议控制顺序，不应持有全局 host 锁，也不能阻塞其他 endpoint 的连接和会话。

### 3.7 重新定义连接故障和会话故障的归属

连接层负责分类：

- TCP 断开。
- TLS I/O 失败。
- heartbeat 超时。
- receive loop、writer 或 transport 失败。
- 临时 connect 失败。

这些错误首先产生 `ConnectionOffline` 或 `ConnectionRecovering`，不直接操作某个磁盘卡片。

会话层负责分类：

- 认证材料无效。
- 远端 disk ID 不一致。
- 容量或只读属性等稳定 metadata 不一致。
- 明确不可恢复的协议 session 错误。
- 用户主动关闭。

这些错误只收束对应 logical session，不能直接关闭同 endpoint 的其他 session。

协议帧损坏或明确连接级不可恢复错误可以终止当前 generation；是否恢复各个 logical session 仍由 reconnect 策略和 typed error 决定。

### 3.8 重新定义 I/O 的恢复边界

所有网络读写都必须经过 logical session 的 availability gate：

```text
Ready(binding)
  -> 使用当前 generation 执行 I/O

WaitingConnection / Reconnecting / Attaching
  -> 保留在 logical session 的等待队列

Closing
  -> 唤醒并取消

Terminal
  -> 返回明确终态错误
```

每个待处理 I/O 至少需要记录：

- logical session ID。
- session revision。
- 提交序号。
- 读/写类型。
- offset/length。
- 当前尝试的 generation。
- 是否已经把请求提交给远端。
- 当前等待原因。
- 取消状态。

跨 generation 重试规则必须区分：

- 尚未发出的请求，可以在新 binding 上重新提交。
- 已经发出但未收到 response 的请求，必须按当前项目已有的幂等/覆盖语义决定是否重试。
- 不能因为读写方便而无条件重复写入。
- 不支持 exactly-once 时，日志和文档必须明确限制。

等待队列必须有界，close/exit 必须可以唤醒所有 waiter，不能通过无限创建线程解决挂起问题。

### 3.9 将 rescan 收缩为 endpoint 触发器

本阶段 rust-cli 的 `rescan` 如果保留，职责只能是：

1. 根据现有逻辑配置校准 desired session 和 endpoint route。
2. 收集离线 endpoint。
3. 跳过在线、正在连接、自动重连中和单次重连中的 endpoint。
4. 原子投递一次 `OneShotReconnect`。
5. 投递完成后立即返回“本轮任务已提交”。

rescan 不负责：

- 自己 auth/open/describe。
- 等待所有盘恢复。
- 统一持有 candidate。
- 直接修改物理 connection。
- 通过全局锁阻塞其他 add/close/read/write。

如果当前 rust-cli 没有正式 rescan 命令，则先在 core 测试支持中验证该语义，再决定是否将命令暴露给 shell；不能为了测试临时写第二套 rescan。

### 3.10 重构 rust-cli 的 host 适配器

`CliHost` 迁移后的职责应收缩为：

- 解析 stdio 命令。
- 将命令转换为 core runtime intent。
- 管理 BackendRust target 与 `NetworkMedia` 的宿主绑定。
- 保存本地显示/挂载所需的最小引用，不复制 core 最终状态。
- 等待初始 auth/open/describe 结果并打印。
- 订阅异步事件并格式化输出。
- 在 close、exit 时提交明确的 cancel/close intent。

`CliHost` 不再负责：

- 直接按 server URL 创建第二套 runtime。
- 自己遍历 session 触发恢复。
- 自己决定 generation 是否过期。
- 自己拼接 auth/open/describe 的重连流程。
- 在多个位置判断 connection 是否空闲并做 cleanup。
- 通过字符串错误判断 recoverable/terminal。

### 3.11 保留 rust-cli 的命令体验

命令语法可以保持现有形式，内部语义改为 runtime intent：

```text
auth <server_url> <claim_code> [target=<id>|<id>] [cache=<true|false>] [reconnect=<true|false>]
```

推荐结果输出至少包含：

```text
connection endpoint=... phase=... generation=... attempt=...
session logical_id=... phase=... binding_generation=... wire_session_id=...
mounted target=... reconnect_enabled=... cache_enabled=...
```

敏感信息约束继续有效：

- 不打印领盘码。
- 不打印 proof、verifier 或 secret。
- 不把完整认证材料写入诊断快照。
- server URL 是否脱敏需要沿用当前 CLI 输出约定；若输出真实地址只用于明确联调命令，诊断文件仍需按项目安全口径处理。

异步状态应使用稳定事件名，不依赖人类错误文本解析。

### 3.12 为 tauri-client 保留适配边界

本阶段不把 Tauri 工作流复制到 core，但需要：

- 为 Tauri 现有 `connection_pool` 提供可替换的 core 入口。
- 为 `opened_sessions` 提供 logical session/binding 查询或事件映射。
- 保持 `NetworkMedia` 可以只依赖逻辑 session 的 availability 和当前 binding。
- 明确 Tauri 后续应删除的重复职责：连接池状态、重连 worker、旧 generation 判断和重扫中的连接恢复编排。
- 不让 core 依赖 Tauri、Vue、Tauri command、持久化配置或 UI 状态。

如果公共 API 变更导致 Tauri 暂时无法构建，必须在同一轮同步修复最小编译适配；不能留下长期双 API 或隐式兼容桥。

### 3.13 处理旧实现和目录结构

重构时按 `network-core` 的真实子组件重新组织文件：

- connection 组件收纳物理连接、generation、尝试和 worker。
- session 组件收纳逻辑 session、binding、availability 和 attach。
- runtime/event 组件收纳协调层和事件定义。
- protocol/auth/transport 保持底层协议和 I/O 层次。

如果同一语义前缀下文件持续成组，按开发原则收成目录，不继续用 `xxx_a.rs`、`xxx_b.rs` 长期平铺模拟组件。

迁移结束后删除：

- 旧的 runtime 直接拥有 session 恢复的路径。
- rust-cli 自己编排 reconnect 的重复入口。
- 不再需要的兼容字段、双份状态和旧测试。

### 3.14 同步文档和作用域约束

需要同步检查和更新：

- `docs/projects/rust-cli/README.md`。
- `docs/projects/rust-cli/network.md`。
- `docs/projects/tauri-client/network.md` 中与 core 边界相关的部分。
- `windows/rust-cli/AGENTS.md` 中已经过时的网络盘范围描述。
- `windows/network-core` 的模块说明和测试说明。
- 本 TODO 和实现 progress。

文档更新必须描述迁移完成后的唯一事实，不保留“旧 model 也可用”的历史双轨口径。

## 4. 实现细节

### 4.1 推荐的运行时对象关系

```text
NetworkRuntime
  ├─ EndpointRegistry
  │    └─ EndpointEntry
  │         └─ ConnectionManager
  │              ├─ PhysicalConnection(generation N)
  │              ├─ ConnectionAttempt
  │              ├─ heartbeat/receive/write workers
  │              └─ endpoint task coalescing
  │
  ├─ LogicalSessionRegistry
  │    └─ LogicalSession
  │         ├─ DesiredRoute
  │         ├─ AuthCredentials
  │         ├─ SessionRevision
  │         ├─ AvailabilityGate
  │         └─ ActiveBinding
  │
  ├─ BindingCoordinator
  │    ├─ ConnectionOnline -> attach scheduler
  │    ├─ ConnectionOffline -> binding invalidation
  │    ├─ generation/revision validation
  │    └─ per-session terminal/retry decisions
  │
  └─ Event/Snapshot publisher
```

这是逻辑关系示意，不要求一次性新增所有类型。第一版必须优先成立以下最小闭环：

- 一个 runtime 管多个 endpoint。
- 一个 endpoint 同时最多一个物理 connection worker。
- 一个 endpoint 可以挂多个 logical session。
- 一个 logical session 同时最多一个有效 binding。
- generation 变化会解除旧 binding 并触发新 attach。

### 4.2 Endpoint 状态机

建议保留以下最小状态：

```text
Offline
Connecting
Online(generation)
OneShotReconnecting(attempt_id)
AutoReconnecting(attempt_id, retry_at)
Closing
```

状态转移原则：

```text
Offline
  -> Connecting
  -> Online(generation)

Online
  -> Offline / AutoReconnecting

Offline
  -> OneShotReconnecting
  -> Online 或 Offline

OneShotReconnecting
  -> Online 或 Offline

AutoReconnecting
  -> Online 或继续退避

任何状态
  -> Closing
```

`OneShotReconnecting` 与 `AutoReconnecting` 只在策略上不同，不能使用两套连接 worker。

### 4.3 LogicalSession 状态机

建议将物理连接状态和 session 阶段分开：

```text
Detached
WaitingConnection
Authenticating(generation)
Opening(generation)
Describing(generation)
Ready(binding)
RetryWaiting
Closing
Terminal
```

并单独保存：

```text
DesiredState::Open
DesiredState::Closed
ReconnectPolicy::Disabled
ReconnectPolicy::Auto
```

不能用单个 `phase` 同时表达“想不想打开”“当前有没有连接”“是否正在认证”和“是否终态”。

### 4.4 Generation、attempt、revision 的使用规则

至少需要三类版本：

| 版本 | 作用 |
| --- | --- |
| connection generation | 区分物理连接生命周期 |
| connection attempt ID | 区分每一次连接/重连尝试 |
| session revision | 区分逻辑 session 配置、close、删除和重新创建 |

每个异步任务必须携带它需要校验的版本。任务执行前后都检查：

- endpoint 仍然存在。
- connection generation 仍匹配。
- attempt 仍然是当前有效尝试。
- logical session 仍存在。
- session revision 没变化。
- desired state 仍然允许该任务。
- 应用和 session 没有进入 closing。

固定丢弃示例：

- generation 7 的断开事件不能清除 generation 8。
- revision 3 的 attach 成功不能写入 revision 4 的 session。
- 已删除 session 的迟到 open 结果不能重新创建正式 binding。
- attempt 2 的失败不能覆盖 attempt 3 已经 online 的连接。

### 4.5 Attach 的原子提交点

`auth/open/describe` 的中间结果不能直接写入最终逻辑状态。推荐步骤：

1. 按当前 generation 创建临时 attach context。
2. 在 control lane 完成 AuthStart/AuthFinish。
3. 使用本次 auth 结果执行 SessionOpen。
4. 使用本次新 wire session 执行 SessionDescribe。
5. 校验远端 disk ID、容量、只读属性等稳定 metadata。
6. 再次检查 generation、revision、desired state 和 closing 状态。
7. 原子发布新的 `SessionBinding`。
8. 关闭或收束任何失效的旧临时 wire session。
9. 唤醒 availability gate 和可恢复 I/O。

如果第 6 步失败，不能把已完成的临时 open 结果提交到正式 session；必要时在当前 generation 上发送正常 close 并丢弃临时 wire session。

### 4.6 认证材料和 wire 身份

逻辑 session 可以保存重新认证所需的最小材料，但必须分层：

- `AuthCredentials`：逻辑 session 生命周期内的最小重连材料。
- `AuthGrant`：当前 generation 上一次认证返回的临时结果。
- `wire_session_id`：当前 generation 上一次 SessionOpen 返回的临时协议身份。

禁止：

- 将旧 `auth_id` 用到新 connection。
- 将旧 wire `session_id` 用到新 generation。
- 把领盘码复制到多个无关对象或日志。
- 把临时 auth grant 当成逻辑 session 永久身份。

关闭、删除和进程退出时要释放逻辑 session 保存的认证材料；具体是否加入内存清零能力，应结合现有类型和依赖，不能为了形式引入无必要复杂度。

### 4.7 Endpoint 任务合并

连接任务合并键：

```text
EnsureConnection(EndpointKey)
```

会话 attach 合并键：

```text
AttachSession(LogicalSessionId, SessionRevision, ConnectionGeneration)
```

合并规则：

- 同 endpoint 的多个 session 需求加入同一个连接推进者。
- 同一个 session 的重复 attach 只保留一个有效任务。
- 新的自动重连需求可以升级当前 endpoint 策略，但不能新建 worker。
- 新增 session 只加入 endpoint 的 session 集合，不复制 connection。
- close/delete 提升 revision 并取消旧任务。

### 4.8 事件与快照

核心事件建议至少包括：

```text
ConnectionOnline
ConnectionOffline
ConnectionRecovering
SessionWaitingConnection
SessionAttachStarted
SessionBindingReady
SessionBindingLost
SessionAttachRetryable
SessionTerminal
IoSuspended
IoResumed
IoCancelled
```

事件是事实通知，不是 UI 命令。每条事件应包含所需的 endpoint、logical session、generation、attempt 或 revision。

快照至少提供：

- endpoint phase。
- current generation。
- current attempt 和 retry 时间。
- connection pending 数量、heartbeat 状态和 transport 状态。
- logical session phase、desired state、reconnect policy。
- binding generation 和 wire session ID 的存在性；敏感值不必原样输出。
- availability gate 状态。
- pending I/O 数量和最老等待时间。
- 最近一次 typed error。

CLI 和未来 Tauri 只读取快照，不在外层复制状态后再维护一套 reconnecting 判断。

### 4.9 rust-cli 的同步命令和异步事件关系

`auth` 命令可以继续等待初始 attach 结果，以保持当前人工使用体验：

```text
提交 CreateLogicalSession
  -> 等待 SessionBindingReady 或 SessionTerminal
  -> 打印 auth/open/describe 的最终结果
```

但等待过程中必须允许：

- 其他 endpoint 命令继续被处理。
- 异步 reconnect 事件继续打印。
- 用户输入 close/exit 解除等待。
- 不持有整个 shell 的全局锁。

如果当前 shell 是单线程逐行同步读取，则需要把网络 runtime 和事件输出放到独立 worker/通道中，确保 shell 的阻塞等待不会饿死网络处理。stdio 只是控制面，不得成为 network-core 的执行线程。

### 4.10 rust-cli 的 BackendRust 绑定

Backend target 和 `NetworkMedia` 属于 rust-cli 宿主层与逻辑 session 的绑定，不属于物理 connection。

要求：

- `NetworkMedia` 只依赖逻辑 session 的可用性和当前 binding。
- 连接替换不重新创建 target。
- target ID 在 recoverable disconnect 期间保持稳定。
- terminal、主动拔出、删除和退出才按宿主策略收束 target/media。
- cache worker 和直通 I/O 必须通过同一个 logical session availability gate。
- 不能把 `Arc<GatewayConnection>` 作为长期磁盘身份保存到 host 的业务对象中。

### 4.11 关闭和清理顺序

逻辑 session close：

```text
DesiredState -> Closed
  -> 提升 session revision
  -> 唤醒/取消等待 I/O
  -> 停止新的 attach
  -> 关闭当前 wire session
  -> 解除 binding
  -> 释放认证材料
  -> 通知 endpoint 更新 demand
```

endpoint cleanup：

```text
没有任何仍需 endpoint 的 logical session
  -> 停止自动重连
  -> 关闭物理 connection
  -> 进入 Closing/Offline
```

单个 session close 不能直接无条件关闭共享 endpoint。应用退出则进入全局 closing，拒绝新任务并按有界 deadline 收束所有 endpoint/session。

### 4.12 错误类型和边界闸口

需要统一 typed error 或明确 enum，至少区分：

- `ConnectionUnavailable`。
- `TransportFailure`。
- `HeartbeatTimeout`。
- `ProtocolFatal`。
- `AuthenticationFailed`。
- `SessionUnavailable`。
- `MetadataMismatch`。
- `Cancelled`。
- `Closing`。

分类只在 network-core 的边界入口完成。rust-cli 和 Tauri 不得根据错误字符串决定是否重连、是否 invalid 或是否删除 target。

### 4.13 测试支持边界

可以保留 `network-core` 的 `test-support` feature，用于：

- 创建纯内存或本地 TCP 测试 server。
- 控制连接建立、server stop/restart 和响应顺序。
- 注入旧 generation 迟到事件。
- 注入 open reject、metadata mismatch、heartbeat timeout。
- 统计 pending I/O、attach task 和 worker 数量。

测试支持只能帮助测试同一个核心实现，不能产生生产模式之外的第二套连接逻辑。

## 5. 问题约束

### 5.1 不修改协议和服务端

- 不增加 session resume token。
- 不增加跨连接请求 ID。
- 不增加服务端去重。
- 不修改 `backend_id` 的服务端生成语义。
- 不通过服务端保存 session 来绕过客户端 binding 重建。

如果未来需要 exactly-once 或真正的 wire session resume，应另立协议/服务端设计，不得混入本 TODO。

### 5.2 不引入第二套 rust-cli 网络模式

禁止以下结构：

```text
rust-cli 普通模式 -> 旧 GatewayRuntime
rust-cli matrix 模式 -> 新 ConnectionManager
tauri-client -> 第三套实现
```

允许的形式是：

```text
rust-cli stdio adapter
  -> 唯一 network-core runtime

tauri adapter
  -> 同一个 network-core runtime
```

测试参数只能改变 demand、reconnect policy、故障注入或输出，不得选择另一条实现路径。

### 5.3 不直接复制 Tauri 业务状态

不得把以下内容直接复制到 network-core：

- Tauri 的磁盘卡片字段。
- Vue/UI 的 loading 和 badge 状态。
- Tauri 配置文件结构。
- Tauri command 的错误包装。
- Tauri 的 rescan 页面工作流。
- `DiskRuntimeStatus` 的 UI 专用三态。

core 只提供通用网络事实和事件；Tauri 后续自行把它们映射成“已挂载/未挂载/无效”和“重连中”。

### 5.4 不把 backend_id 当作跨重启逻辑身份

服务端重启后 `backend_id` 可能变化。客户端恢复时：

- 稳定 remote disk identity、容量和只读属性一致：允许建立新 binding。
- 只有 backend_id 变化：不能单独判 invalid。
- remote disk identity、容量或只读属性不一致：进入明确的 metadata terminal。

测试和日志必须同时记录前后值是否变化，但不得把 backend_id 变化误报成协议失败。

### 5.5 读写重试的安全约束

- read 请求原则上可以在新 binding 上重新发起，但仍需防止旧 response 串入新请求。
- write 请求必须区分“尚未发送”和“已经发送但无回应”。
- 未确认服务端是否提交前，不能无条件重复写入并宣称安全。
- 固定 offset 覆盖写只能在已有项目语义允许的范围内恢复。
- 用户主动取消优先于重连恢复。

### 5.6 资源和并发约束

- 一个 endpoint 最多一个物理连接 worker。
- 一个 logical session 最多一个当前 attach worker。
- pending I/O 和 attach task 必须有界。
- 不允许每个等待请求创建无界线程。
- control lane 不能被数据面长时间占用。
- 重连退避必须有界，并支持立即取消。
- worker 必须有明确 stop、唤醒和 join/收束路径。
- 不能为状态快照持有会阻塞热路径的全局互斥锁。

### 5.7 stdio 控制面的约束

- stdout 输出要稳定、可读、可脚本解析。
- stderr 只用于无法归入正常事件的启动/诊断错误，需与现有约定保持一致。
- shell 读取 stdin 时不能阻塞 network-core 的接收、heartbeat、重连和 I/O waiter。
- 命令等待必须有取消和退出路径。
- 单实例协议投递不能把第二进程的生命周期混入 network-core。

### 5.8 联调环境约束

- 涉及真实 socket 的本地 server 验证在 PVE Win10 上进行，不把本机自连当作最终实机证据。
- 长期运行的 gateway、storer、rust-cli 使用对应 MCP 的交互式终端。
- 服务端直接使用现有主机工作目录，不增加额外 Docker 层命令。
- GPD Win11 是低性能真实机器，适合补充低调度余量验证，不作为构建机。
- GPD 当前没有 Rust/Node/Git/VS/Npcap/Wireshark，产物必须从本机分发。
- 大文件优先使用 Linux `fallocate` 或 Windows `fsutil`，不使用 `dd` 做慢速全盘填充。
- 远端服务端存储有限，镜像最多 10 GiB，公网测试数据量保持小规模。
- 每轮测试前必须确认构建提交号、产物大小和 SHA-256，禁止使用不确定版本。

### 5.9 安全约束

- 领盘码、proof、verifier 和其他认证材料不能写入普通日志、YDDR 快照或提交文件。
- 远端回传日志前检查是否包含敏感信息。
- 格式化测试盘前确认盘符、容量和设备身份，禁止误操作系统盘。
- 清理进程时不能误杀 MCP runner、HTTP 分发服务或其他测试主机基础服务。

### 5.10 兼容和迁移约束

可以在一个连续重构提交中暂时让旧调用口帮助编译迁移，但完成后必须：

- 所有调用方切换到新边界。
- 删除旧的直接 runtime/session 包含路径。
- 删除长期兼容桥和重复字段。
- 删除只为旧模型服务的测试。
- 更新正式文档和模块说明。

不能以“先保留旧 API 以后再清理”为完成标准。

## 6. 开发原则

本 TODO 严格遵循 [`docs/development/development-principles.md`](../development/development-principles.md)。以下约束直接映射到本阶段工作。

### 6.1 极简核心原则

- 第一版只实现单进程、多个 endpoint、每 endpoint 一个当前 generation、每 logical session 一个 binding。
- 只实现当前真实需要的自动重连、单次重连、重新 auth/open/describe 和 I/O 挂起。
- 不提前实现多连接并行、wire session resume、exactly-once、跨进程共享 runtime 或可插拔协议。
- rust-cli 只增加必要的 stdio 命令/参数，不做第二套 UI 或 IPC。
- 测试先证明最小闭环，再决定是否增加更多恢复策略。

### 6.2 激进更新原则

- 一旦矩阵模型成立，直接替换旧的 runtime 直接拥有 session 恢复路径。
- 不在旧 `GatewayRuntime` 外面再包一个 `MatrixRuntime` 长期共存。
- 不保留“旧 auth/open 重连”和“新 attach scheduler”两条生产路径。
- 不用兼容壳掩盖连接/session 边界没有真正拆开的问题。

### 6.3 单一真实来源原则

- endpoint 状态、物理 connection 和 generation 只归 `ConnectionManager`。
- logical session、desired state、I/O 和取消只归 session 层。
- binding 只归 `BindingCoordinator` 或明确的 binding registry。
- protocol/transport 只归 network-core 的底层模块。
- rust-cli 只保存 Backend target 和输出所需的最小宿主引用。
- Tauri 后续只读取 core 事实，不复制一份连接状态再自行演化。

### 6.4 边界闸口原则

- endpoint 规范化和连接任务合并只有一个入口。
- recoverable/terminal 分类只有一个 network-core 边界。
- auth/open/describe 的控制互斥只有一个 control lane 入口。
- binding 发布只有一个带 generation/revision 校验的原子入口。
- logical session 唯一性、close/cancel 和 I/O availability 约束必须集中收口。
- CLI 参数只在 shell parser 校验，core 接收已经成立的 typed intent。

### 6.5 结构重构与层次依赖原则

- 重构目标是拆开职责，不是把现有大对象重新包在一个更大的 manager 中。
- 优先形成“底层 transport/protocol -> 物理连接 -> endpoint 协调 -> logical session/binding -> 宿主适配器”的多层结构。
- connection、session、binding、event 和 I/O 要有清晰目录边界。
- 同一语义前缀的模块达到稳定成组后，收成目录，不长期平铺文件。
- 不让 `network-core` 依赖 Tauri/UI；rust-cli 和 Tauri 依赖 core，而不是 core 反向依赖宿主。
- 重构后必须修改所有引用方，不能只增加新目录而保留旧入口作为长期隐式分支。

### 6.6 删除优先原则

- 新模型成立后删除旧的 session-contained-by-runtime 关系。
- 删除 `CliHost` 中重复的连接复用、重连和 generation 判断。
- 删除重复状态字段和只同步状态的回调链。
- 删除无效、重复或只验证旧模型的测试。
- 任何新增 wrapper、adapter 或兼容层都必须说明生命周期，并在迁移结束时有明确删除条件。

### 6.7 测试覆盖原则

- 测试重点放在 generation 迟到消息、session revision、任务合并、共享 endpoint、关闭竞态和 I/O 挂起，而不是只补初始 auth 成功。
- 每次改变状态机都同步更新单元、集成和真实 socket 测试。
- 测试要覆盖资源释放、worker 停止、close/exit 唤醒、旧响应隔离和服务端重启后的 metadata 处理。
- 失效测试要删除或重写，不能让测试继续固化旧模型。
- 必须有 rust-cli stdio 到 core runtime 的真实调用测试，不能只测试 core 内部状态机。

### 6.8 文档跟随实现原则

- 实现、正式网络文档、rust-cli README、作用域约束、progress 和 TODO 必须保持同一事实。
- 重构完成后不能同时保留“connection 包含 session”和“矩阵接线”两套正式描述。
- 文档记录当前行为、边界、支持范围和限制，不把历史中间态当作可用能力。
- `AGENTS.md` 等作用域文档如果与真实代码冲突，必须同步修正。

## 7. 测试和联调说明

### 7.1 推荐实施顺序

1. 只读盘点 network-core、rust-cli 和 Tauri 的公共 API、测试入口及调用关系。
2. 在 `network-core` 先建立纯内存状态机和本地 TCP 测试支持，不改变协议。
3. 实现 endpoint/connection/generation 的唯一连接闸口。
4. 实现 logical session、binding 和 attach scheduler。
5. 把 generation/revision 迟到事件和关闭竞态测试补齐。
6. 将 `rust-cli` 的 host 和 shell 迁移为 stdio adapter。
7. 完成 rust-cli 的本地纯测试和真实 TCP 测试。
8. 确认 Tauri 至少能完成必要的编译适配，不能出现第二套 core API。
9. 在 PVE Win10 上进行本地 server 真实联调。
10. 在 Linux server 上进行公网小流量断线恢复联调。
11. 根据需要在 GPD Win11 上补低性能实机验证。
12. 更新正式文档和 progress，删除旧实现和旧测试。

### 7.2 network-core 单元测试

至少覆盖以下状态窗口：

#### Endpoint 和 worker 合并

- 同一个 endpoint 的多个 `ensure_connection` 只建立一个 connection worker。
- `Connecting` 期间再次请求不会重复 connect。
- `AutoReconnecting` 期间的 rescan 不创建第二个 one-shot worker。
- one-shot 需求升级为 auto reconnect 时复用当前 attempt。
- 不同 endpoint 可以并行连接，互不阻塞。
- endpoint 没有任何逻辑 session demand 后可以有界关闭。

#### Generation 隔离

- generation N 断开后，generation N+1 已在线时旧断开事件被忽略。
- 旧 reader/heartbeat/writer 退出不能清除新 binding。
- 旧 response 不能完成新 generation 请求。
- 旧 notice 不能关闭新 generation 的 logical session。
- 旧 attempt 的失败不能覆盖新 attempt 的成功。

#### Session 和 binding

- logical session 在断线后仍然存在。
- binding 失效后 session 进入等待，而不是直接丢失逻辑身份。
- 新 generation 必须重新 auth/open/describe。
- 新 `wire_session_id` 被发布前，旧 binding 不可继续发送数据。
- 一个 logical session 同时不会有两个 active binding。
- close/delete 提升 revision 后，迟到 attach 不得复活 session。

#### Attach 控制流程

- `ConnectionOnline` 后才调度 attach。
- session 先创建、connection 后上线时能够 attach。
- connection 先上线、session 后创建时能够立即 attach。
- auth/open/describe 顺序正确。
- 同 endpoint 的协议互斥仍成立。
- 不同 endpoint 的 attach 可以并行。
- open 成功但 describe 失败时临时 wire session 被收束。

#### 故障分类

- TCP 断开进入 recoverable connection 状态。
- heartbeat timeout 进入 recoverable connection 状态。
- 认证失败只使对应 session terminal。
- metadata mismatch 只使对应 session terminal。
- 协议帧损坏按 typed fatal 处理。
- 用户 close 不会触发自动重连。

#### I/O 挂起和取消

- reconnecting 期间新 I/O 进入 availability gate。
- 未发出的 read 在新 binding 上恢复。
- 已发出的 read 的旧 response 不会串线。
- write 按“未发出/已发出未回应”区别处理。
- close/exit 能唤醒所有 waiter。
- wait 队列有界，不能无限建线程。

#### 多 session 策略

- 同 endpoint 的两个 session 可以一个 `reconnect=true`、一个 `reconnect=false`。
- 启用重连的 session 恢复时，不启用重连的 session 不会破坏 endpoint。
- 单个 session terminal 不影响同 endpoint 的其他 Ready session。
- 一个 endpoint 故障不影响另一个 endpoint。

#### backend metadata

- backend_id 变化但稳定 metadata 相同，恢复成功。
- remote disk ID 变化，进入 terminal。
- 容量变化，进入 terminal。
- read_only 变化，进入 terminal。

### 7.3 rust-cli 单元和集成测试

至少覆盖：

- `auth` 参数解析，包括 reconnect 缺省、true、false、重复键和非法值。
- stdio 命令向 core runtime 提交正确 typed intent。
- `auth` 初始等待期间仍能处理异步事件和 close/exit。
- `state` 输出 endpoint、generation、logical session 和 binding 状态。
- reconnect 事件输出顺序稳定。
- close/exit 不等待无界网络操作。
- `yumedisk://` 仍按原单实例规则投递，不进入 core 的连接状态机。
- Backend target 在 recoverable disconnect 期间保持稳定。
- terminal 后 target、media 和 session 按宿主策略收束。
- 不打印领盘码和认证 secret。

### 7.4 纯 TCP 对照实验

先不接 transport 之外的复杂服务端能力，在 `network-core` test-support 中使用本地 TCP server 验证：

- 建立连接、发送 Hello 和正常控制流程。
- server 端主动关闭 socket。
- client 端发现 connection offline。
- connection 重建后 generation 增加。
- client 重新执行 auth/open/describe。
- 新 wire session 能处理后续 read/write。
- 旧 session ID 和旧 response 不会作用到新绑定。

该实验的重点是验证连接/session 矩阵和事件版本隔离，不把失败归因到公网、TLS、Windows 驱动或文件系统。

### 7.5 PVE Win10 本地 server 联调

按照[联调环境说明](../development/joint-debugging-environment.md)执行：

- 构建在本机完成。
- 客户端产物分发到 PVE Win10。
- 本地 server 也在 PVE 上运行，不在本机启动 server 代替该验收。
- `gateway`、`storer`、`rust-cli` 用交互式终端启动。
- 测试盘不超过远端主机约束，优先使用 `fsutil` 快速分配文件/镜像。

推荐流程：

```text
PVE 启动 whole/gateway/storer
  -> PVE 启动 rust-cli
  -> auth ... reconnect=true
  -> 正常挂载并记录 state
  -> 进行读写
  -> 停止 PVE server
  -> 观察 connection/session/binding/I/O 状态
  -> 重启同一 server
  -> 等待新 generation 完成 auth/open/describe
  -> 继续读写并校验哈希
```

验收重点：

- rust-cli 进程没有因为 connection lost 退出。
- reconnect session 的 target 不被错误清理。
- 断线期间 I/O 等待而不是立即失败。
- server 恢复后不需要重新执行 auth 命令即可恢复。
- 重新建立的 wire session ID 与旧值不同。
- backend_id 变化不单独导致 invalid。
- close/exit 能在 server 离线时有界完成。

### 7.6 Linux server 公网联调

使用 `linux_server-root` 运行服务端，端口和工作目录严格以联调文档、现场探测和当前 server 配置为准。

流程：

1. 在本机确认 commit、产物大小和 SHA-256。
2. 通过联调文档的 HTTP 入口把 rust-cli 分发到 PVE。
3. 在 PVE 复核产物 SHA-256。
4. 在 Linux 交互终端启动 gateway/whole。
5. PVE rust-cli 通过目标 server URL 执行 auth。
6. 进行小规模读写并保存源/目标哈希。
7. 停止 Linux server，观察 reconnect、pending I/O 和 generation。
8. 重新启动 Linux server，等待 attach 完成。
9. 继续读写并再次校验哈希。
10. 回传日志和状态输出，按大小及 SHA-256 复核。

公网测试只用于验证真实链路和调度窗口，不使用大规模数据制造无意义带宽消耗。

### 7.7 GPD Win11 低性能实机补充

GPD Win11 的作用是补充 Atom x7-Z8750、4 逻辑处理器、约 8 GiB 内存和无线网络条件下的运行验证：

- 只运行本机构建后分发的 rust-cli，不在 GPD 构建。
- 下载入口使用 `http://192.168.0.100:11000/`。
- 需要回传时在 GPD 交互终端启动：

  ```powershell
  python -m http.server 10402 --bind 0.0.0.0 --directory <directory>
  ```

- 本机使用 `http://gpd_pocket1:10402/<path>` 获取结果。
- 不同时运行多个重型环境枚举、压测和日志分析任务。
- 命令超时要结合低性能主机解释，不能把慢命令直接等同于客户端失联。
- 当前没有 Npcap/Wireshark，抓包优先在服务端或链路另一端完成。

GPD 重点观察：

- stdio shell 是否饿死网络 worker。
- 低调度余量下 heartbeat、reconnect 和 attach 是否仍然推进。
- server 离线时 I/O wait、close 和 exit 是否有界。
- 低性能环境是否出现重复 worker、旧 generation 串线或状态更新滞后。

### 7.8 证据记录格式

每轮测试至少保存：

- 代码 commit。
- 客户端构建产物大小和 SHA-256。
- server 构建产物和启动参数。
- endpoint、端口和实际拓扑。
- 连接 generation/attempt 时间线。
- 每个 logical session 的 revision、phase、reconnect policy 和 binding generation。
- 旧/新 wire session ID 是否变化。
- server 停止、恢复和第一次成功 I/O 的时间。
- pending I/O 数量、最老等待时间、取消数量和最终结果。
- 读写的 offset/length、完成状态和内容哈希；不保存业务 payload。
- stdout/stderr、network-core 诊断快照和服务端日志。
- 测试结束后的进程、终端、target 和临时文件清理结果。

推荐用时间线记录：

```text
T0  ConnectionOnline generation=1
T1  SessionBindingReady logical_session=... wire_session=...
T2  IO write submitted generation=1
T3  Server stopped
T4  ConnectionOffline generation=1
T5  IO suspended pending=...
T6  ConnectionOnline generation=2
T7  Auth/Open/Describe completed generation=2
T8  SessionBindingReady wire_session=new
T9  IO resumed/completed
```

### 7.9 最低通过标准

本阶段只有同时满足以下条件，才能认为 network-core/rust-cli 重构完成：

- core 中不存在 connection 直接拥有并裁决 logical session 生命周期的旧主路径。
- rust-cli 不再自行实现第二套 connection/session/reconnect 逻辑。
- 一个 endpoint 下多个 logical session 能共享一个物理连接推进者。
- 同 endpoint 下不同 reconnect 策略互不错误干扰。
- generation、attempt 和 revision 的迟到事件测试全部通过。
- 新连接一定重新执行 auth/open/describe，旧 wire 身份不被复用。
- recoverable connection fault 不会错误删除 reconnect session、target 或 media。
- terminal session fault 只影响对应 logical session。
- 未完成 I/O 能按规则等待/恢复或被 close/exit 有界取消。
- stdio shell 不会阻塞 heartbeat、接收、重连和 I/O waiter。
- 本地 PVE socket 联调通过。
- Linux server 公网小流量联调通过。
- 必要时 GPD 低性能实机验证通过或记录明确的环境性限制。
- 代码、正式文档、AGENTS、progress 和 TODO 已同步到唯一实现口径。
- 旧的 host 连接/重连主路径和失效测试已删除；为兼容尚未迁移的 Tauri 调用方保留的旧构造入口只能委托到同一个 `ReconnectCoordinator`，不得形成第二份状态或 worker。

在以上证据完成前，不把 rust-cli 实验结果直接宣称为 tauri-client 已完成；Tauri 只能在后续接入同一个已验证的 `network-core` 模型。

## 8. 当前实现进度

### 8.1 已完成的代码收束

- `NetworkRuntime` 已成为 rust-cli 初始连接、认证、开盘、描述、逻辑 session 注册和矩阵 binding 的唯一入口。
- 同一规范化 endpoint 的并发 acquire 只产生一个物理连接推进者，generation 由 endpoint 级单调计数器分配。
- `GatewayRuntime` 已移除 logical session 弱引用列表、session 注册序号和 worker 所有权；这些状态归 endpoint 级 `ReconnectCoordinator`。
- 自动重连使用稳定 logical session 和可替换 binding；恢复时重新执行认证、开盘和描述，不复用旧 wire session 或旧请求上下文。
- `rust-cli` 的 `CliHost` 已删除原有 connection/runtime/matrix 的重复维护和直接 auth/open/describe 编排，只把 stdio 参数转换为 `NetworkSessionRequest` 并负责 BackendRust/NetworkMedia 适配。
- 已覆盖 endpoint 复用、generation 单调性、完整 attach、矩阵初始 binding、自动重连 binding 切换、逻辑 session 注销以及同一 runtime 复用单一协调器的测试。
- `network-core` 全量单线程测试通过：108 个；`rust-cli` 全量单线程测试通过：72 个；`tauri-client` 后端 `cargo check` 通过。
- rust-cli 网络正式文档和 `windows/rust-cli/AGENTS.md` 已同步到新的唯一入口和职责边界。

### 8.2 真实联调结论（已完成）

代码重构、rust-cli 改造和本轮真实环境验收已经完成。本轮使用恢复后的
`pve-2500k-scnc-vm_win10`，没有使用 2080Ti 临时主机，也没有修改正式联调文档中的环境口径。

构建与分发核对：

- 当前提交为 `ed3a6aa`，工作树在联调前干净。
- PVE 上运行的 `rust-cli.exe` 大小为 `6182912` 字节，SHA-256 为
  `136A46DA6A4E4E61196830EF60AA2FBC309EC8E9F16C66B6D11331D3E189C4B7`。
- Linux 上运行的 whole `storer` 来自同一提交，大小为 `8274323` 字节，SHA-256 为
  `C20372FF0B014442D351AF998F87A24B04E96DD15FD0FDDD08163D2D98F0FE32`；旧的
  `/work/yumedisk-public-smoke/storer` 没有被当作当前版本使用。

PVE 本地 whole 验收：

- 在 PVE 上使用 `127.0.0.1:10712` 启动当前 whole，rust-cli 使用
  `reconnect=true` 完成挂载；测试盘为确认过的非系统盘，容量 512 MiB，挂载盘符为 `F:`。
- 服务端停止后，客户端进程、逻辑 session、Backend target 和盘符均保留；一个无缓存
  64 MiB 写入在断线期间等待，服务端恢复后继续完成。
- 源文件与目标文件大小均为 64 MiB，SHA-256 均为
  `3B6A07D0D404FAB4E23B6D34BC6696A6A312DD92821385E5AF7C01C421351`。
- 恢复后的 `debug` 显示 `transport=ready`、`disk_count=1`、
  `command_failures=0`、`protocol_failures=0`；随后执行 `exit` 返回码为 0。

Linux 公网 whole 验收：

- 在 `/work/yumedisk-public-smoke-ed3a6aa` 使用当前 Linux whole，监听
  `0.0.0.0:10711`；PVE rust-cli 通过 `sxjc1.staticplant.top:10711` 完成
  `auth` 和 `reconnect=true` 挂载。
- 已完成 64 MiB 公网写入，并在服务端停止/重启后确认客户端仍保留 target 和
  `transport=ready`；恢复后再次完成 4 MiB 写入，源文件前 4 MiB 与目标 SHA-256 均为
  `BB9F8DF61474D25E71FA00722318CD387396CA1736605E1248821CC0DE3D3AF8`。
- Linux 服务端日志确认重启后接受了来自 PVE 的新 TCP 连接；rust-cli 全程未退出，
  恢复后的 `debug` 显示 `command_failures=0`、`protocol_failures=0`。
- 256 MiB/96 MiB 额外负载尝试受测试盘剩余空间限制，未作为重连成功证据；它只说明
  联调数据必须先核对剩余空间，不能把磁盘空间不足误判为网络或矩阵问题。

证据边界：

- `rust-cli debug_network_mount` 当前输出的是 `DiskSession` 的当前 session 字段；whole
  服务端重启后 session allocator 可以重新从低值分配，因此不能仅凭这个字段证明新旧
  数字 ID 必然不同。新连接和重新 attach 由服务端新连接日志、transport 状态、恢复后
  I/O 以及 core 单元测试共同确认；如需单独审计 wire session 前后值，应后续补充专用
  snapshot 字段，不能从现有 CLI 文本反推。
- GPD 低性能实机不是本阶段最低验收前提，本轮未在 GPD 上重复该场景；其约束和后续
  低性能验证范围仍以联调文档和本 TODO 的 7.7 为准。

本 TODO 的 network-core/rust-cli 重构最低标准已满足：core 统一持有连接/session/matrix
生命周期，rust-cli 只保留 stdio 宿主职责，PVE 本地和 Linux 公网均验证了断线保留、
重连恢复、恢复后读写以及有界退出。Tauri 仍不因本 TODO 自动宣称完成，后续接入继续
复用同一个 `NetworkRuntime`。
