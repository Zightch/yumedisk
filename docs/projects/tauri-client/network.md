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
      -> endpoints[ServerUrl]（当前物理连接、代次、租约、恢复循环）
      -> logical sessions[LogicalSessionId]
    -> opened_sessions[(server_url, remote_disk_id)] -> logical id + DiskSession + Arc<CompactSession>
    -> drafts[draft_id] -> items[*] -> DiskSession + Arc<CompactSession>
    -> pending_recoveries[(NetworkDiskKey, revision)]
    -> pending UI/reconcile signals
  -> BrowserImportPreviewState
    -> preview entries[*] -> logical id + DiskSession + Arc<CompactSession>
  -> DiskCatalog
    -> DiskRuntimeStore
  -> BackendRust
    -> managed disk
      -> NetworkMedia
```

唯一状态归属如下：

- 运行时只持有端点表、逻辑会话登记表、关闭标志和事件出口；端点持有当前物理连接代次、连接推进、租约和恢复执行状态；
  连接持有传输、队列、心跳、认证授权和未完成请求；逻辑会话持有身份、元数据、绑定、版本、状态和控制事务。
- `NetworkClientState` 只保存已经建立的 `DiskSession` 句柄、对应 `CompactSession`、draft、待恢复意图、待消费事件和
  media invalidation 信号，不复制物理连接、代次或恢复状态机。
- `DiskRuntimeStore` 保存本地盘配置、主状态和 Backend devid 绑定；同步期间会暂泊等待脏数据排空的 `NetworkMedia`，但不持有
  物理连接或重连状态。
- `BrowserImportPreviewState` 保存确认前的预览队列、领盘码、可恢复的 Auto session 和同一份 compact 句柄。
- `NetworkMedia` 只在建盘后存在（挂载期间，或系统弹出后等待同步期间停泊在 `DiskRuntime` 上），作为应用层 `Media` 实现 `ByteIo + DiskCallbacks` 并持有 `DiskSession`；物理连接切换对它透明，释放前必须等 cache 与接管队列排空或显式丢弃。

## 身份与唯一性

- 端点表直接以规范化后的 `ServerUrl` 为键，对应 `NetworkRuntime` 端点表中的一个端点。
- 物理连接代次在同一端点内单调推进，由端点内部持有；旧代次和旧 wire session 的迟到结果只丢弃。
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
- 网络盘系统弹出后，如果介质上还有接管记录（`adopted_count() != 0`）或 cache 脏块（`cache_busy()`），runtime 保持 `Syncing` 并继续持有 `Media`，卡片显示“同步中”，主操作变为“停止”。安全删除的同步严格分两步：先把介质 cache 的脏块写到远端并等到 clean，之后才按队列顺序把接管记录直接写到远端；接管记录不经过 cache。cache flush 失败时不写接管记录，记录留在队列里稍后重试；单条直写失败时放回队首按原顺序重试，不重排。后台 worker 与释放排空共用同一顺序闸门，直写不会插到 flush 前面。只要还有接管记录或 cache 脏块，runtime 就保持 `Syncing`，flush/直写失败也通过这个状态可见；`DiskRuntime::needs_sync` 只在 `cache_busy || adopted_count != 0` 时阻止释放，两者都为空后自动释放 `Media` 并回到 `Unmounted`；用户点击“停止”会调用 `discard_pending()` 丢弃剩余数据并直接回到 `Unmounted`。
- 系统弹出由 BackendRust 在 `StopRequest` 时做可逆准备并保持 cache 不动；`StopResult` 的裁决写回由 BackendRust 内部完成，宿主忽略这两个事件。成功移除以 `DeviceRemoved` 收尾，宿主收到 `DeviceRemoved` 后按 `Adopt` 拆除介质，并把仍有接管记录或 cache 脏块的网络盘置为 `Syncing`。`StopResult` 失败时 BackendRust 把 staging 按正常写路径写回（有 cache 进入 cache，无 cache 直接写远端），磁盘保持挂载状态；宿主不删盘、不进入 `Syncing`。
- “连接中”是网络盘卡片右上角辅助字段，不是第四种主状态；它覆盖启动初次连接、自动恢复和用户提交的无效盘恢复。
- 已挂载网络盘发生可恢复断线时保持 `Mounted + 连接中`，未挂载网络盘保持 `Unmounted + 连接中`。
- `Unmounted` 表示“逻辑 session 仍可用、尚未挂到 Windows”。主动拔出只卸下 Backend devid /
  Windows 挂载，保持 Auto logical session 常驻，卡片回到 `Unmounted`，可再次挂载而无需恢复。
- 逻辑 session 只在进程退出、彻底删除网络盘（撤销窗口结束后的 commit）、或故障/terminal 路径清理。
- 运行时 reconcile 会纠正“卡片仍是已挂载/未挂载，但 opened session 已缺失、已关闭或 terminal”
  的漂移；正在恢复（pending recovery 或 session 重连中）的盘保持原主状态并显示“连接中”。
- 无效网络盘点击“重试无效网络盘”后显示 `Invalid + 连接中`；成功后清除无效原因和连接中字段。

连接中只来自该盘自己的逻辑会话状态（`status().reconnecting`）或 pending recovery intent，不从同 endpoint 其他盘推导。

## NetworkRuntime 职责范围

### endpoint 获取

同一 `server_url` 的首次 connect 只有一个推进者，其余调用等待该结果；不同端点可以并行连接。
`NetworkRuntime::acquire_endpoint` 返回 RAII `EndpointLease`，持有期间阻止端点空闲回收；释放由 Drop 完成。
绑定同一端点的逻辑会话（包括正在打开的会话）或持有租约期间，不回收端点；没有会话、清理操作或租约才回收。

已经保存的网络盘、草稿项和浏览器导入预览都使用 `ReconnectPolicy::Auto`。UI 的“测试连接”通过
`create_network_draft` 完成：先用 acquire 获取端点租约做连接检查，成功后建立草稿；没有单独的测试连接命令。
草稿添加和导入预览创建并保存自己的 Auto session；确认时优先复用这个 session，只有它已经关闭或进入 terminal
才用保存的领盘码重建一次新的 Auto session。前台等待只观察调用时的当前连接恢复轮次，不会跨后续轮次无限等待。

### session 打开

统一打开顺序为：

```text
reserve LogicalSessionId
  -> 创建 CompactSession(cache=false, compression_enabled) 并注入 CompactCodec
  -> NetworkRuntime::open_session(NetworkSessionRequest)
     -> 登记打开中的逻辑会话；确保/复用 endpoint 当前物理连接
     -> 校验注入端口的 advertised_versions
     -> 连接 open lane: AuthStart/AuthFinish -> SessionOpen -> CompactRenegotiate -> SessionResume -> SessionDescribe
  -> 发布逻辑 DiskSession 并返回
```

任何步骤失败都由网络核心撤销尚未发布的会话、关闭已打开的 wire session，并只在端点真正空闲时回收；
打开失败只让本次调用返回错误，不发送 `SessionTerminal`。应用 shutdown 开始后，进行中的打开不得再发布
session。宿主拿到 `DiskSession` 后只保存它，不再有独立的“打开结果”或矩阵投影。

### 压缩版本与 cache 档

手动挂载、自动挂载和恢复后的挂载共用同一入口。宿主在目录锁内取得盘配置和会话，释放目录锁后协商 Compact，建盘前再次核对盘实例、未挂载状态、配置和逻辑会话。已更换的会话不能用于建盘。同一网络盘的更新与挂载不并行协商，争用返回 `disk-busy`；其他盘仍可读写目录。

应用先为每个逻辑会话创建一份 `Arc<compact::CompactSession>`：会话打开时 cache 关，已保存网络盘恢复使用盘配置的
压缩开关，草稿和导入预览创建时压缩关（`false`），随后把同一份句柄通过 `host_media::CompactCodec` 注入会话。版本表只由 compact 句柄维护：

- 压缩关：`{0}`
- 压缩开 + cache 关：`{0, 1, 2}`
- 压缩开 + cache 开：`{0, 1, 2, 3}`

磁盘配置和挂载确定后（设置页切换开关、挂载前或恢复后的挂载前），宿主调用 `host_runtime::network::renegotiate_compact_profile`：先更新同一 compact 句柄的 cache/压缩开关，
再取当前广告版本集的最大值作为目标版本，与 `session.compact_version()` 比较；已是目标版本时不发控制帧，否则调用
`DiskSession::refresh_compact()`。网络核心在自身流程中：

1. 读取并校验注入端口的当前广告版本集；本地校验失败直接返回错误，不暂停数据面、不改绑定、不发关闭通知；
2. 冻结新的数据请求准入，等待已接收分片全部送入发送队列，再按普通优先级发送 `SessionPause`（无超时）并等待 PauseAck；
3. PauseAck 到达时若仍有旧数据响应未回，按会话级损坏处理；否则等待旧请求响应完成本地解码或错误处理；
4. 用第 1 步的版本集发送 `CompactRenegotiate`（5 秒预算）并校验服务端选中版本；
5. 发送 `SessionResume`（5 秒预算），成功后一次性提交新版本并恢复数据请求，新请求使用新版本。

旧版本上下文在切换完成前保持可用；不在队列里改写旧帧。设置页切换开关、挂载前确认配置都走这一条调用。

### 自动重连

```text
endpoint offline（连接断开 / 心跳超时 / GatewayShutdown）
  -> 当前物理连接代次结束
  -> Auto logical sessions 进入 WaitingBinding 并等待端点恢复循环
  -> 端点建立新物理连接代次
  -> 逐个会话重新 auth/open/negotiate/resume/describe
  -> 校验 metadata 并发布新绑定
  -> 唤醒阻塞的数据 I/O
```

断线期间 `NetworkMedia`、Backend devid、Windows 盘符和等待绑定的读写保持。`ReadAt`/`WriteAt` 在会话可用性
等待中挂起，不取消、不伪造成功、不由 Tauri 重建 devid；自动重连会话的读可在新绑定上等待重试，已经发出的写
随连接结束返回错误，不自动重发。

连接级损坏分两类：

- 不可自动恢复：Hello 协议失败、TLS 握手/证书/主机名校验失败、传输层帧长度错误、协议头或
  opcode/session 配对错误、认证或开盘响应体非法、心跳非 OK 或非法 body、TLS record 处理失败、
  非法通知或服务端请求帧；受影响已发布逻辑会话进入终态，端点停止自动恢复，由事件 reconcile 清理对应盘；
- 可自动恢复：DNS/TCP 失败或超时、TLS 握手超时、Hello I/O 超时、心跳超时、认证/会话打开超时、网络断开或
  GatewayShutdown；固定会话终结，Auto 会话等待端点新代次恢复。

会话级损坏（读写响应状态/解码/长度/格式非法、协商/恢复/描述超时、暂停排空顺序违规、会话控制响应非法）只关闭目标逻辑会话并
在连接存活时向对端发送目标会话的 `ProtocolError` 关闭通知，不关闭物理连接；Auto 会话在原端点的存活连接上自动恢复，
固定会话进入终态。metadata 容量/只读属性不匹配仍终止目标会话。恢复时只比较 `disk_size_bytes` 和 `read_only`；
`backend_id` 不保证跨 storer 重启保持不变，允许变化并使用新的 `SessionDescribe` 更新。

DNS 解析、TCP、TLS 握手和 Hello 共用 5 秒 bootstrap 预算；认证、会话打开、描述、重协商和恢复的每笔控制请求各有 5 秒预算，
`SessionPause` 无超时。端点恢复循环逐会话尝试，可恢复失败按 250ms 起、逐次翻倍、上限 5s 的退避重试；一个会话的
临时失败不阻塞同端点其他会话。

gateway 下发 `SessionCloseNotice(RouteLost)` 时，Auto 会话只清除该逻辑会话的旧绑定，并在当前存活物理连接上重新执行
auth/open/renegotiate/resume/describe；固定会话进入终态，由事件 reconcile 清理对应盘。其他盘的挂载和 I/O 不变。恢复期间
确认 transport 断开才升级为端点新代次；`GatewayShutdown` 直接结束当前连接代次。未启用自动重连的会话和终态 notice 不进入后台恢复。

网络核心的端点自动恢复期间，storer 离线时 gateway 可能在 `AuthStart` 或 `AuthFinish` 返回 `ErrAuthFailed`；该状态统一映射为
可重试的 `UnauthorizedDisk`，临时 `OpenRejected` 也按退避重试。恢复中的会话保持 `WaitingBinding` 和“连接中”，不产生
`SessionTerminal` 事件。一次性打开会话的路径（草稿添加、导入预览、提交时重建）和无效盘恢复 worker 新建会话收到这两类错误时直接返回失败或把盘标为 `Invalid`，不进入无限重试。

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
  -> 已有 live/Auto session 直接复用（重连中则保持 pending）
  -> 需要新建 session 的请求每组共享一个 EndpointLease
  -> 逐盘按 Auto 策略执行 auth/open/renegotiate/resume/describe
  -> 独立发布成功、继续重试或 Invalid 结果
```

恢复入口不扫描配置、不重建内存盘、不执行文件盘重新发现，也不等待网络、认证、metadata 或挂载结束。
重复点击只增加尚未存在的盘键。shutdown、开始删除（进入撤销窗口）后，pending 意图会被清理；拔出
不清理 logical session。迟到结果不能复活已删除或已退出的对象。

同一个 endpoint 的多个逻辑盘共享 `NetworkRuntime` 的物理连接。worker 在需要新建 session 的整组任务期间持有 `EndpointLease`，
即使某个逻辑盘 auth/open 失败，也不会让 endpoint 在下一个逻辑盘开始前被空闲回收。逻辑盘故障只清理该盘；
连接级临时失败保留恢复意图，等待下一轮 Auto attempt；租约 Drop 后由运行时统一判断是否回收端点。

恢复成功后用新 metadata 更新网络盘配置，通过后端统一自动挂载入口按 `auto_mount` 决定是否建 Backend devid；
该入口与首次 App Session ready 后的自动挂载共用同一决策和执行规则。恢复连接成功不等同于已挂载；挂载失败保留
`Unmounted`，等待后续刷新或手动挂载。

## 添加、草稿与浏览器导入

浏览器导入的 URI 形态、主实例投递和预览队列见 [浏览器导入协议](./browser-import.md)。

### 草稿和导入准备

测试连接通过创建网络草稿完成：`create_network_draft` 只做当前 endpoint 的一次连接检查（取得后释放端点租约，不创建逻辑会话）并建立草稿。创建草稿后，添加草稿项在锁外
通过 `NetworkRuntime::open_session` 执行 Auto `auth/open/renegotiate/resume/describe`，成功后保存
`LogicalSessionId + DiskSession + Arc<CompactSession> + SessionMetadata + 领盘码`。当前 attempt 失败立即返回前台错误，
不等待后台后续 attempt。endpoint 正在 Auto 恢复时，调用方固定观察进入时已经进行中的 attempt；该轮失败后，即使后台
立即开始下一轮也不能把后续成功倒灌给本次前台操作。

浏览器导入预览的 prepare 同样创建 Auto session，并在预览状态中保存领盘码、逻辑 session、同一份 compact 句柄和
metadata。预览取消、准备失败或迟到结果被丢弃时，关闭并注销对应逻辑会话，不能遗留 endpoint 或 session。测试连接（草稿创建）、
草稿项和导入都不主动触发同 endpoint 无效网络盘恢复；网络盘只由恢复意图和后台协调器推进。

### 提交接管

草稿提交先锁定当前 revision，在目录锁外准备各项会话；提交时才重新持有目录锁。未提交时撤销该 revision 的提交标志，释放目录锁后只关闭本轮新建的临时会话。提交草稿或确认导入时：

1. 重新校验唯一远端盘键和 backend 键。
2. 如果保存的 Auto session 仍可用，复核逻辑会话 `status()` 为可用（Ready 且连接可用）；不得重复执行 auth/open。
3. 如果保存的 session 已关闭或 terminal，先关闭旧逻辑会话，再使用保存的领盘码创建新的 compact 句柄和
   Auto session 执行一次 `auth/open/renegotiate/resume/describe`。
4. 在唯一校验入口检查所有待提交 session 与已有盘、其他草稿项之间的远端盘键和 backend 键不冲突；草稿提交在持久化前
   再次复核所有待提交 session 仍可用。
5. 以复核后的 metadata 建立本地 runtime，持久化成功后登记 Auto session 和同一份 compact 句柄；已复用的 session
   直接完成所有权转移，新建的 session 也不再重复注销。
6. 任一步失败都关闭本轮新建的 session，保留草稿、领盘码、服务器地址和预览输入。

重新打开是提交前的最后一次验证，不会自动重放一个已经发出且结果不确定的添加操作。测试成功到点击添加
之间发生断线时，前台只等待当前提交需要的这一次尝试；失败立即返回，不继续观察后续后台重连。复核时若发现
Auto session 已关闭、终止或正在重连，本次提交失败，不借助其后台恢复能力继续提交；导入确认只在复用或重建
session 后执行一次可用性检查。

草稿提交、导入确认、无效盘恢复和已保存网络盘挂载共享 `network/handover.rs` 的会话准备与丢弃原语：复用可用
Auto session、关闭并重建 terminal session、校验远端盘身份、通过 `uniqueness::ensure_unique_network_disk` 做
唯一性检查、失败时只关闭本轮新建的临时 session。运行时插入与持久化回滚通过 `disk` 服务的网络盘提交入口完成。

## 事件、清理与迟到结果

`NetworkRuntime` 通过事件出口上报带逻辑身份的 `SessionTerminal`、`SessionDataChanged`、`RemoteSessionClosed`
和 `ConnectionDisconnected`。Tauri 的 runtime event handler 只把 `SessionTerminal` 和 `SessionDataChanged` 排入待处理集合；
`RemoteSessionClosed` 与 `ConnectionDisconnected` 由核心内部处理，宿主不消费。Tauri 的 runtime event watcher 每 100ms
唤醒一次，排空 BackendRust 和 network-core 的当前积压，执行事件 reconcile，并在状态、cache busy 或重连集合变化时
发出 `network-runtime-changed`。recovery worker 无待恢复项时等待通知（空闲超时 5s），需要重试时等待 1s 后重新分组。
事件 reconcile 负责：

- `DeviceRemoved` 后若 `Adopt` 失败，保留 devid 和待接管标志，下一轮重试；期间拒绝冷拔和删除。网络会话失效后拆盘失败也保留 devid，不把仍在后端的盘标成已释放。
- `SessionDataChanged` 通知驱动失败时按逻辑会话重新排队，下一轮重新匹配当前挂载。

- 可恢复断线只改变 session 的 reconnecting 状态；卡片由 watcher 读取 `reconnecting_disk_keys()` 刷新为“连接中”，不拔盘。
- terminal 网络盘 session 只清理匹配的 `DiskRuntime`、Backend devid 和 opened session；terminal 草稿项只清理
  失效运行时 session，保留草稿项和领盘码等待提交时重建。
- 一个逻辑 session 的 terminal 不能污染同 endpoint 的其他逻辑盘。
- 旧 generation、旧 revision、已删除盘和已替换 session 的迟到事件直接丢弃。
- 介质失效、会话终态和数据变更共用事件队列。先处理带原因的会话终态，再按逻辑会话 ID 去重并匹配介质失效和数据变更；同一张盘重建会话后不会被旧介质回调清理。

主动拔出/弹出只卸挂载，不关闭 Auto logical session，也不断开仍在使用的连接。草稿取消、导入预览取消、应用退出，以及
网络盘彻底删除（`commit_deleted_network_session`，撤销窗口结束后）才关闭对应逻辑会话：`DiskSession::close()` 停止数据面并唤醒
等待、解除绑定、从运行时摘除，清理该会话的 wire 会话，并在连接存活时发送目标会话 `NormalClose` 通知；清理完成后才触发端点空闲判断，
只有该连接没有其他逻辑会话（含打开中）、清理操作和租约时才断开物理连接。重复关闭幂等。

应用退出先标记 exiting，清空 Tauri 的 opened/draft/pending recovery 状态，再调用 `NetworkRuntime::close_all()`；
`close_all()` 直接停止全部会话并硬断所有 TCP/在途连接尝试，不发送会话关闭通知，也不等待对端确认。退出、主动拔出
和彻底删除按 Discard 拆除磁盘，不等待 cache/flush；只有安全删除（资源管理器弹出、托盘安全删除硬件）走 Adopt。
关闭、彻底删除或 shutdown 之后的恢复任务只允许关闭自己持有的临时 session，不得插入新的常驻 session。

## 启动和 UI 协作

启动链为：

```text
restore_client_state
  -> query_home_disk_list
  -> open_app_session
  -> notify_app_session_ready
     -> recovery worker 按 pending_recoveries 为已保存的网络盘创建/恢复 Auto session
     -> 后端首次自动挂载一次（与恢复后的自动挂载共用同一入口）
  -> 前端重新读取快照并退出启动覆盖
```

启动时网络盘可能短暂显示 `Invalid + 连接中`；内存盘和文件盘不因网络恢复失败而改变介质语义。前端只
消费 `runtimeDisks` 和 `reconnecting`，不维护待自动挂载列表，不自行复制 session 或 endpoint 状态。
托盘重新显示主窗口不重复触发自动挂载。

协议动作的唯一网络恢复 URI 是：

```text
yumedisk://network?action=retry-invalid-network-disks
```

它只提交恢复意图并立即返回。缺少 action、未知 action、多余 query 参数、错误 host 或 path 在协议入口拒绝。
主实例和次实例复用同一单实例转发链；App Session 尚未 ready 时只暂存一次动作，ready 后幂等消费。

## 数据面与 transport

`NetworkMedia` 转发实际容量范围内的 `ReadAt`/`WriteAt`。`DiskSession` 按协议上限拆片，缓存路径继续使用
现有 cache 的尾块、flush 和 cache busy 语义。网络重连不改变这些数据语义。

大请求按帧上限切成互不重叠的分片，由网络核心的固定上限可复用 worker 并发处理；不再为每次大请求按分片
新建线程。任一分片失败只记录第一条错误并停止领取新分片，已经在途的分片各自结算；调用方通常拿到首个错误，
若任一分片发生会话级损坏则优先按损坏处理。空请求直接成功，偏移加法溢出按 `InvalidArgument` 返回。数据请求在发送队列满时等待容量，不设单笔数据面超时；
会话关闭和连接失效唤醒等待并返回确定错误。

磁盘卡片的“缓存中”徽标只由 BackendRust `DiskSnapshot.cache_busy` 派生（主窗口透出为 `HomeDiskListItemDto.cache_busy`），表示介质缓存里还有未落盘数据；staged 但还没进介质的写不算缓存。拔出和退出确认使用 `has_unflushed_writes(snapshot)`，即 `cache_busy || pending_write_fragments > 0`，覆盖介质缓存和已进入 staging、提交线程还没拷进介质的写片段。连续传输时缓存按链路速度持续刷出，提交线程又会在一笔提交期间把介质实例借出，单次 `cache_busy()` 采样经常读不到忙态，因此不能用一次采样推断整条链路空闲。

业务 transport 由 `network-core` 的单个 I/O owner 独占非阻塞 socket 与 TLS 状态，使用 `mio` readiness
同时推进读写。发送入队通过 waker 唤醒 owner，不允许先清空发送队列再读 socket。

连接层 outbound 维护 heartbeat、urgent、normal 三个有界队列；当前 frame 不可中断，下一帧按 heartbeat、
urgent、normal 选择；普通/urgent 队列满时等待容量，连接关闭或会话淘汰唤醒并失败。TLS I/O pump 推进
`read_tls`、TLS record、明文 frame 解码、明文写入和密文排空，不把 socket 等待隐藏在业务读写调用内。

`SessionPause` 不设总超时：网络核心冻结新读写准入并等待已接收分片全部送入发送队列，Pause 排在已有旧数据之后；
PauseAck 到达时若仍有旧数据响应未回，按会话级损坏处理，否则等待旧请求完成本地解码或错误处理后，发送
`CompactRenegotiate` 与 `SessionResume`（各 5 秒预算）。网络核心不把已排队的旧版本帧改写为 raw；旧请求按原版本结算，切换成功后
新请求使用新版本。

## 代码落点

- `network-core/src/runtime.rs`：运行时入口、端点/逻辑会话登记和事件出口。
- `network-core/src/endpoint.rs`、`network-core/src/endpoint/`（`connection.rs`、`recovery.rs`）：端点物理连接代次、租约、单轮建连推进和恢复循环。
- `network-core/src/connection.rs`、`network-core/src/connection/`（`socket.rs`、`dispatch.rs`、`request.rs`、`control.rs`、`open.rs`、`lifecycle.rs`、`snapshot.rs`、`types.rs`）：单代传输/TLS、发送队列、心跳、认证授权、未完成请求、控制事务和诊断快照。
- `network-core/src/session.rs`、`network-core/src/session/`（`handshake.rs`、`control.rs`、`data.rs`、`lifecycle.rs`、`notices.rs`）：逻辑会话身份、绑定、状态、初始打开/恢复握手、compact 刷新、读写与关闭。
- `network-core/src/transport.rs`、`protocol.rs`、`codec.rs`：跨平台传输、协议边界和编解码端口；帧解码与协议单元测试分别在 `network-core/src/transport/tests.rs`、`network-core/src/protocol/tests.rs`。
- `network-core/src/diagnostics.rs`、`error.rs`、`types.rs`、`work_pool.rs`、`threads.rs`：只读诊断快照、稳定错误类别、公开类型和数据面/运行时线程池。
- `network-core/src/probe.rs`、`network-core/src/test_support.rs`、`network-core/src/test_support/`、`network-core/tests/basic.rs`、`network-core/tests/no_threads.rs`、`network-core/tests/probe.rs`、`network-core/tests/runtime/`：`probe`/`test-support` 特性下的低层探针、回环网关与运行时集成测试。
- `windows/host-media/src/network/compact_codec.rs`：共享 `CompactCodec`，把 `Arc<compact::CompactSession>` 注入 `PayloadCodec`。
- `windows/host-media/src/network/media.rs`：网络盘 `Media` 实现、cache 路径选择和系统弹出接管队列；`rust-cli` 与 `tauri-client` 共用。
- `windows/tauri-client/src-tauri/src/state/network_client/`：session/compact 句柄、draft、恢复意图和信号。
- `windows/tauri-client/src-tauri/src/network/session_ops.rs`：Tauri 到 `NetworkRuntime` 的唯一 session 入口。
- `windows/tauri-client/src-tauri/src/network/handover.rs`：共享的网络盘会话准备、复用/重建、丢弃与 runtime 提交原语。
- `windows/tauri-client/src-tauri/src/network/uniqueness.rs`：远端盘键与 backend 键唯一性检查入口。
- `windows/tauri-client/src-tauri/src/network/draft_flow/`：草稿 prepare、Auto 接管、commit、cleanup 和命令入口。
- `windows/tauri-client/src-tauri/src/network/recovery.rs`：无效网络盘恢复 coordinator/worker。
- `windows/tauri-client/src-tauri/src/network/event_reconciler.rs`：terminal、data-changed、media 统一处理。
- `windows/tauri-client/src-tauri/src/network/runtime_flow/`：网络盘挂载、弹出与删除会话流程。
- `windows/tauri-client/src-tauri/src/disk/`：统一磁盘目录服务，负责 runtime 修改、持久化与回滚、live compact 重协商、syncing 收尾、状态对账和自动挂载。
- `windows/tauri-client/src-tauri/src/protocol/`：`yumedisk://` URI 解析与动作分发。
- `windows/tauri-client/src-tauri/src/browser_import_preview/`：导入 preview 队列、prepare、confirm 和 dismiss。
- `windows/tauri-client/src-tauri/src/state/client_state.rs`、`disk/reconcile.rs`：状态持有与统一对账入口。
- `windows/tauri-client/src/features/homeBootstrap/`：会话启动、主页磁盘目录与主题组合式函数；`homeBootstrap` 只做装配。

## 验证范围

本地自动验证覆盖：

- 同 endpoint 多 session 复用与关闭隔离、端点租约、Auto 会话重连状态和 compact 刷新只在目标版本变化时发起。
- recovery intent 去重、shutdown 丢弃 pending、endpoint 分组及 active lease。
- 草稿/导入的 Auto session 复用、terminal 重建和提交登记，失败时保留输入并清理本轮新建 session。
- 文件盘重复路径和打开失败保持 `Unmounted`。
- 协议动作的合法 URI、缺少/未知/多余参数及错误 host/path。

本地自动测试通过后，才进入 PVE 自动联调；PVE 联调之后再执行导入、草稿、测试连接、无效网络盘恢复动作与重连并发
矩阵的人工验收。联调和人工验收不属于本轮本地实现阶段。
