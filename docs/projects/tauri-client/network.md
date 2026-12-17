# tauri-client 网络运行时

## 定位

本文档描述 `tauri-client` 当前网络盘实现。协议字段和 wire 语义以
`docs/protocols/network/` 为准；本文只规定客户端宿主的状态归属、业务入口、并发约束、故障分流和
清理顺序。

客户端统一复用 `network_core::NetworkRuntime`。Tauri 不维护第二套 connection pool、物理连接状态机
或 auth/open 协议实现。

## 对象结构

```text
ClientState
  -> NetworkClientState
    -> NetworkRuntime
      -> endpoints[EndpointKey]
        -> GatewayRuntime
          -> physical connection generation
          -> Auto reconnect coordinator
      -> matrix(endpoint <-> logical session <-> wire binding)
      -> logical sessions[LogicalSessionId]
    -> opened_sessions[(server_url, remote_disk_id)]
    -> drafts[draft_id]
    -> pending_recoveries[(NetworkDiskKey, revision)]
    -> pending UI/reconcile signals
  -> BrowserImportPreviewState
    -> preview entries[*]
  -> DiskCatalog
    -> DiskRuntimeStore
  -> BackendRust
    -> managed disk
      -> NetworkMedia
```

唯一状态归属如下：

- endpoint、物理 connection、generation、logical session、wire binding、重连阶段和终态由
  `NetworkRuntime` 持有。
- `NetworkClientState` 只保存已经建立的 session 句柄、draft、导入预览关联和待恢复意图，不复制物理连接状态机。
- `DiskRuntimeStore` 保存本地盘配置、主状态和 Backend devid 绑定，不持有 connection。
- `BrowserImportPreviewState` 保存确认前的预览队列、领盘码和可恢复的 Auto session。
- `NetworkMedia` 只在盘已挂载时存在，持有 `DiskSession`；物理连接切换对它透明。

## 身份与唯一性

- `EndpointKey` 是规范化后的 `server_url`，表示一个服务端 endpoint。
- `ConnectionGeneration` 是同一 endpoint 每次物理连接的单调递增代次。
- `LogicalSessionId` 是客户端逻辑盘会话的身份，跨物理重连保持不变。
- wire session ID 只在一个 generation 内有效，不能作为逻辑盘身份。
- `local_disk_id` 是本地盘卡片和 `DiskRuntime` 的身份。
- `(server_url, remote_disk_id)` 是远端盘唯一键。
- `(server_url, remote_backend_id)` 是同一服务端上的后端存储唯一键。

客户端只接受带 scheme 和端口的 `zydn://`、`zydns://` URL。path、query、fragment、userinfo、缺失
host 或端口在共享 `ServerUrl` 解析阶段拒绝。重复检查集中在 `network/uniqueness.rs`，远端 backend ID
只来自成功的 `SessionDescribe`。

## 磁盘主状态与连接中

`DiskRuntimeStatus` 当前有四种主状态：`Mounted`、`Unmounted`、`Syncing`、`Invalid`。

- 内存盘和文件盘在 App Session ready 后只允许 `Mounted` 与 `Unmounted`。
- 文件盘打开失败只表示本次挂载失败，保持 `Unmounted`，不写入持久化 `Invalid`。
- 网络盘可以处于 `Invalid`，表示尚未建立或已经终止的不可恢复逻辑 session。
- 网络盘系统弹出后，如果介质上还有接管记录或 cache 脏块，runtime 保持 `Syncing`，卡片显示“同步中”，主操作变为“停止”。安全删除的同步严格分两步：先把介质 cache 的脏块写到远端并等到 clean，之后才按队列顺序把接管记录直接写到远端；接管记录不经过 cache。cache flush 失败时不写接管记录，记录留在队列里稍后重试；单条直写失败时放回队首按原顺序重试，不重排。后台 worker 与释放排空共用同一顺序闸门，直写不会插到 flush 前面。只要还有接管记录或 cache 脏块，runtime 就保持 `Syncing`，flush/直写失败也通过这个状态可见；排空后自动回到 `Unmounted`；用户点击“停止”会丢弃剩余数据并直接回到 `Unmounted`。
- 系统弹出由 BackendRust 在 `StopRequest` 时接管 staging 并保持 cache 不动；`StopResult` 成功才按上面的两步写回并等待 `DeviceRemoved` 收尾。`StopResult` 失败时把 staging 按正常写路径写回（有 cache 进入 cache，无 cache 直接写远端），介质恢复回 runtime，卡片保持“已挂载”，不删盘、不进入 `Syncing`。
- “连接中”是网络盘卡片右上角辅助字段，不是第四种主状态；它覆盖启动初次连接、自动恢复和用户提交的无效盘恢复。
- 已挂载网络盘发生可恢复断线时保持 `Mounted + 连接中`，未挂载网络盘保持 `Unmounted + 连接中`。
- `Unmounted` 表示“逻辑 session 仍可用、尚未挂到 Windows”。主动拔出只卸下 Backend devid /
  Windows 挂载，保持 Auto logical session 常驻，卡片回到 `Unmounted`，可再次挂载而无需恢复。
- 逻辑 session 只在进程退出、彻底删除网络盘（撤销窗口结束后的 commit）、或故障/terminal 路径清理。
- 运行时 reconcile 会纠正“卡片仍是已挂载/未挂载，但 opened session 已缺失、已关闭或 terminal”
  的漂移；正在恢复（pending recovery 或 session 重连中）的盘保持原主状态并显示“连接中”。
- 无效网络盘点击“重试无效网络盘”后显示 `Invalid + 连接中`；成功后清除无效原因和连接中字段。

连接中只来自该盘自己的 matrix session phase 或 pending recovery intent，不从同 endpoint 其他盘推导。

## NetworkRuntime 职责范围

### endpoint 获取

同一 `EndpointKey` 的首次 connect 只有一个推进者，其余调用等待该结果；不同 endpoint 可以并行连接。
endpoint acquire 使用 RAII lease，connect/auth/open 进行期间不能被空闲回收。没有已建立的 session、draft、预览、
待打开 session 或 active acquire 时，宿主可以回收 endpoint。

已经保存的网络盘、草稿项和浏览器导入预览都使用 `ReconnectPolicy::Auto`。测试连接只使用
acquire/release 做 endpoint 级连接检查，不创建逻辑盘 session。草稿添加和导入预览创建并保存自己的 Auto
session；确认时优先复用这个 session，只有它已经关闭或进入 terminal 才用保存的领盘码重建一次新的 Auto
session。前台等待只观察调用时的当前连接恢复轮次，不会跨后续轮次无限等待。

### session 打开

统一打开顺序为：

```text
reserve LogicalSessionId
  -> acquire endpoint
  -> serialize endpoint control lane
  -> AuthStart/AuthFinish
  -> SessionOpen
  -> CompactRenegotiate
  -> SessionResume
  -> SessionDescribe
  -> register matrix binding(generation, wire session ID)
  -> publish logical session
```

任何步骤失败都撤销 pending logical session、关闭已经打开的 wire session，并只在 endpoint 真正空闲时回收
endpoint。应用 shutdown 开始后，进行中的打开不得再发布 session。

### 压缩版本与 cache 档

会话在磁盘配置确定之前打开，打开时按 cache 关广告 `{0, 1, 2}`。磁盘配置和挂载确定后，宿主调用
`renegotiate_compact_profile` 把 session 收敛到实际档位：

- 压缩关：`{0}`
- 压缩开 + cache 关：`{0, 1, 2}`
- 压缩开 + cache 开：`{0, 1, 2, 3}`

设置页切换 cache 或压缩开关、以及挂载前确认配置时，都走这一条调用：

1. 停止新的数据请求进入，并设置该 session 的 writer gate；
2. 发送 `SessionPause`；
3. 把该 session 已排队但未发送的压缩帧改写为 raw；
4. 发送 `CompactRenegotiate`；
5. 发送 `SessionResume`；
6. 恢复数据请求和 writer gate。

session 当前版本已经是目标版本时不再发送控制帧。重协商成功后，新进入发送队列的请求使用新版本。

### 自动重连

```text
endpoint offline
  -> Auto logical sessions enter waiting/retry phase
  -> one endpoint reconnect worker creates next generation
  -> each logical session repeats auth/open/renegotiate/resume/describe
  -> validate metadata and publish new binding
  -> wake blocked data I/O
```

断线期间 `NetworkMedia`、Backend devid、Windows 盘符和未完成读写保持。`ReadAt`/`WriteAt` 在 availability
gate 等待，不取消、不伪造成功、不由 Tauri 重建 devid。协议拒绝、认证失败、metadata 不匹配和 session
终止进入逻辑 session 终态，由事件 reconcile 唯一清理对应盘。

物理重连的代次由 `NetworkRuntime` 的内部协调器推进；新连接起步、runtime 替换和回调校验的规则只在
[rust-cli 网络实现的 connection binding 三份表示](../rust-cli/network.md#connection-binding-三份表示) 维护，这里不重复。

gateway 下发 `SessionCloseNotice(RouteLost)` 时，只把该 wire binding 对应的 logical session 置为
`WaitingConnection`，并在当前物理 connection 上重新执行 auth/open/renegotiate/resume/describe。共享 endpoint 上其他盘的
binding、generation、挂载和 I/O 不变。只有恢复过程中确认 transport 已断开，才升级为 endpoint 级恢复；
`GatewayShutdown` 仍直接表达 endpoint 级恢复。已关闭自动重连的 session 和其他终态 notice
不会进入后台 session 恢复。

storer 离线期间，gateway 可能在恢复认证的 `AuthStart` 阶段直接返回 `ErrAuthFailed`。该状态与
`AuthFinish` 的认证失败统一映射为可重试 `UnauthorizedDisk`；它只维持当前盘的“连接中”，不能触发
terminal reconcile。凭据在可达 storer 上被实际拒绝时，前台一次性操作与初始建立流程仍按自身固定终点返回失败。

## 无效网络盘恢复

UI 按钮和协议动作共享唯一后端入口：

```text
UI/协议请求
  -> 短锁收集当前 Invalid 网络盘
  -> NetworkDiskKey 去重并写入 pending_recoveries
  -> 唤醒 recovery worker
  -> 立即返回 accepted

recovery worker
  -> 按 server_url 分组
  -> 已有 live/Auto session 直接复用
  -> 每组持有一个 endpoint acquire lease
  -> 逐盘按 Auto 策略执行 auth/open/renegotiate/resume/describe
  -> 独立发布成功、继续重试或 Invalid 结果
```

恢复入口不扫描配置、不重建内存盘、不执行文件盘重新发现，也不等待网络、认证、metadata 或挂载结束。
重复点击只增加尚未存在的盘键。shutdown、开始删除（进入撤销窗口）后，pending 意图会被清理；拔出
不清理 logical session。迟到结果不能复活已删除或已退出的对象。

同一个 endpoint 的多个逻辑盘共享 `NetworkRuntime` 的物理连接。worker 在整组任务期间持有 active acquire
lease，即使某个逻辑盘 auth/open 失败，也不会让 endpoint 在下一个逻辑盘开始前被空闲回收。逻辑盘故障只
清理该盘；连接级临时失败保留恢复意图，等待下一轮 Auto attempt。

恢复成功后用新 metadata 更新网络盘配置，按 `auto_mount` 决定是否建 Backend devid。恢复连接成功不等同
于已挂载；挂载失败保留 `Unmounted`，等待后续刷新或手动挂载。

## 添加、草稿与浏览器导入

浏览器导入的 URI 形态、主实例投递和预览队列见 [浏览器导入协议](./browser-import.md)。

### 草稿和导入准备

测试连接只做当前 endpoint 的一次连接检查。创建草稿后，添加草稿项在锁外执行 Auto
`auth/open/renegotiate/resume/describe`，成功后保存 `LogicalSessionId + DiskSession + SessionMetadata + 领盘码`。当前 attempt
失败立即返回前台错误，不等待后台后续 attempt。endpoint 正在 Auto 恢复时，调用方固定观察进入时已经进行中
的 attempt；该轮失败后，即使后台立即开始下一轮也不能把后续成功倒灌给本次前台操作。

浏览器导入预览的 prepare 同样创建 Auto session，并在预览状态中保存领盘码、逻辑 session 和 metadata。预览
取消、准备失败或迟到结果被丢弃时，统一注销对应 logical session，不能遗留 endpoint 或 session。测试连接、
草稿和导入都不主动触发同 endpoint 无效网络盘恢复；网络盘只由恢复意图和后台协调器推进。

### 提交接管

草稿或预览 session 不能在未复核的情况下直接成为已经保存的网络盘。提交草稿或确认导入时：

1. 重新校验唯一远端盘键和 backend 键。
2. 如果保存的 Auto session 仍可用，等待并复核当前 session binding、connection generation 和 endpoint
   phase；不得重复执行 auth/open。
3. 如果保存的 session 已关闭或 terminal，先注销旧 logical session，再使用保存的领盘码执行一次 Auto
   auth/open/renegotiate/resume/describe，并校验返回的 remote disk ID 与草稿/预览一致。
4. 在唯一校验入口检查所有待提交 session 的 matrix phase、binding generation 和 endpoint generation 仍为
   `Ready/Online`。
5. 以复核后的 metadata 建立本地 runtime，持久化成功后登记 Auto session；已复用的 session 直接完成
   所有权转移，新建的 session也不再重复注销。
6. 任一步失败都清理本轮新建的 session，保留草稿、领盘码、服务器地址和预览输入。

重新打开是提交前的最后一次验证，不会自动重放一个已经发出且结果不确定的添加操作。测试成功到点击添加
之间发生断线时，前台只等待当前提交需要的这一次尝试；失败立即返回，不继续观察后续后台重连。Auto session
在复核或新建 session 后、持久化前发生 RouteLost 或进入 reconnecting 时，本次提交同样失败，不能借助其后台
恢复能力继续提交。

## 事件、清理与迟到结果

`NetworkRuntime` 只向 Tauri 上报带 logical identity 的 `SessionTerminal` 和 `SessionDataChanged`。事件
reconcile 负责：

- 后台同步、reaper 和事件 reconcile 都是“单次唤醒后处理完当前积压”，不按固定周期轮询。
- 可恢复 connection 变化只刷新卡片，不拔盘。
- terminal 网络盘 session 只清理匹配的 `DiskRuntime`、Backend devid 和 opened session；terminal 草稿项只注销
  失效运行时 session，保留草稿项和领盘码等待提交时重建。
- 一个逻辑 session 的 terminal 不能污染同 endpoint 的其他逻辑盘。
- 旧 generation、旧 revision、已删除盘和已替换 session 的迟到事件直接丢弃。
- media invalidation 与 network terminal 在同一 reconcile 检查入口完成，避免重复清理。

主动拔出只卸挂载，不注销 formal Auto logical session。草稿取消、应用退出，以及网络盘彻底删除
（`commit_deleted_disk`，撤销窗口结束后）才注销对应 logical session。应用退出先标记 exiting，清空
Tauri 的 opened/draft/pending recovery 状态，再调用 `NetworkRuntime::close_all()`。退出、主动拔出和
彻底删除按 Discard 拆除磁盘，不等待 cache/flush；只有安全删除（资源管理器弹出、托盘安全删除硬件）
走 Adopt。关闭、彻底删除或 shutdown 之后的恢复任务只允许关闭自己持有的临时 session，不得插入新的常驻 session。

## 启动和 UI 协作

启动链为：

```text
restore_client_state
  -> query_home_disk_list
  -> open_app_session
  -> notify_app_session_ready
  -> recovery coordinator 为已保存的网络盘注册 Auto session
  -> 前端按快照执行本地/网络自动挂载
```

启动时网络盘可能短暂显示 `Invalid + 连接中`；内存盘和文件盘不因网络恢复失败而改变介质语义。前端只
消费 `runtimeDisks` 和 `reconnecting`，不自行复制 session 或 endpoint 状态。

协议动作的唯一网络恢复 URI 是：

```text
yumedisk://network?action=retry-invalid-network-disks
```

它只提交恢复意图并立即返回。缺少 action、未知 action、多余 query 参数、错误 host 或 path 在协议入口拒绝。
主实例和次实例复用同一单实例转发链；App Session 尚未 ready 时只暂存一次动作，ready 后幂等消费。

## 数据面与 transport

`NetworkMedia` 转发实际容量范围内的 `ReadAt`/`WriteAt`。`DiskSession` 按协议上限拆片，缓存路径继续使用
现有 cache 的尾块、flush 和 cache busy 语义。网络重连不改变这些数据语义。

`disk_session/data_plane.rs` 的大请求分片流水按帧上限切成互不重叠的分片：分片数不超过 1 时串行执行，
超过 1 时用固定上限的线程并发执行。任一分片失败只记录第一条错误，其他线程不再取新分片，已经在途的分片
各自结算；调用方拿到首个错误。空请求直接成功，偏移加法溢出按 `InvalidArgument` 返回。

磁盘卡片的“缓存中”徽标只由 `ManagedDiskSnapshot.cache_busy` 决定，表示介质缓存里还有未落盘数据；staged 但还没进介质的写不算缓存。拔出和退出确认使用 `has_unflushed_writes(snapshot)`，即 `cache_busy || pending_write_fragments > 0`，覆盖介质缓存和已进入 staging、提交线程还没拷进介质的写片段。稳定传输时缓存按链路速度持续刷出，提交线程又会在一笔提交期间把介质实例借出，单次 `cache_busy()` 采样经常读不到忙态，因此不能用一次采样推断整条链路空闲。

业务 transport 由单个 `yumedisk-network-io` owner 独占非阻塞 socket 与 TLS 状态，使用 `mio` readiness 同时
推进读写。发送入队通过 waker 唤醒 owner，不允许先清空发送队列再读 socket。

连接层 outbound 维护 heartbeat、urgent、normal 三个有界队列；当前 payload 不可中断，下一帧按 heartbeat、
urgent、normal 选择。选出的完整 payload 交给 `transport_client` 的 I/O owner，由它调用 `frame` 写长度和
payload。TLS I/O pump 推进 `read_tls`、TLS record、明文 frame 解码以及密文排空，不把 socket 等待隐藏在
业务读写调用内。pause、compact 版本和队列帧改写都在 `gateway_connection` / `disk_session`。

`SessionPause` 在客户端只做两件事：停止发新的 `ReadAt` / `WriteAt`，把 Pause 帧放进 urgent 控制队列。它不等待已经发出的读写完成；这些请求的响应可以早于 pauseack，也可以被扣到 resume 之后。Pause 成功响应到达后，逻辑 session 进入 Paused，之后到达的 data 响应由 writer 的 per-session gate 扣住。`CompactRenegotiate` 之前把已经排队的写请求改回 raw，跨 pause 的帧仍按旧版本处理。

## 代码落点

- `windows/network-core/src/network_runtime/`：endpoint、matrix、logical session 和 Auto 打开流程。
- `windows/network-core/src/matrix_runtime.rs`：endpoint/session/binding 状态与 generation 校验。
- `windows/network-core/src/reconnectable_session/`：endpoint 自动重连和逻辑 session 恢复。
- `windows/network-core/src/disk_session/`：数据面 `ReadAt`/`WriteAt` 与 session 生命周期。
- `windows/network-core/src/transport_client/`：frame 编解码、socket/TLS readiness 驱动和带宽采样。
- `windows/network-core/src/gateway_connection/`：outbound 队列、session/auth 状态机、心跳循环与错误映射。
- `windows/tauri-client/src-tauri/src/state/network_client/`：session、draft、恢复意图和信号。
- `windows/tauri-client/src-tauri/src/network/session_ops.rs`：Tauri 到 `NetworkRuntime` 的唯一 session 入口。
- `windows/tauri-client/src-tauri/src/network/draft_flow/`：草稿 prepare、Auto 接管、commit 和 cleanup。
- `windows/tauri-client/src-tauri/src/workflow/network_recovery.rs`：无效网络盘恢复 coordinator/worker。
- `windows/tauri-client/src-tauri/src/network/event_reconciler.rs`：terminal、data-changed、media 统一处理。
- `windows/tauri-client/src-tauri/src/browser_import_preview/`：导入 preview prepare、Auto 接管和确认。
- `windows/tauri-client/src-tauri/src/backend/disk_service/`：本地磁盘的创建、挂载、弹出、更新与查询。
- `windows/host-media/src/network/media.rs`：网络盘 `Media` 实现、cache 路径选择和系统弹出接管队列；`rust-cli` 与 `tauri-client` 共用。
- `windows/tauri-client/src/features/homeBootstrap/useHomeBootstrap.ts`：快照刷新和自动挂载。

## 验证范围

本地自动验证覆盖：

- 同 endpoint 多 session 复用、endpoint attempt 和 Auto reconnect generation。
- recovery intent 去重、shutdown 丢弃 pending、endpoint 分组及 active lease。
- 草稿/导入的 Auto session 复用、terminal 重建和提交登记，失败时保留输入并清理本轮新建 session。
- 文件盘重复路径和打开失败保持 `Unmounted`。
- 协议动作的合法 URI、缺少/未知/多余参数及错误 host/path。

本地自动测试通过后，才进入 PVE 自动联调；PVE 联调之后再执行导入、草稿、测试连接、无效网络盘恢复动作与重连并发
矩阵的人工验收。联调和人工验收不属于本轮本地实现阶段。
