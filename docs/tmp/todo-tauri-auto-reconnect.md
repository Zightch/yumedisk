# Tauri 网络盘自动重连 TODO

本文档记录 `tauri-client` 网络盘自动重连阶段的目标、实施边界和联调方法。本阶段的测试对象是 `tauri-client` 与 YumeDisk 服务端，重点验证服务端短暂不可用、物理连接重建以及逻辑网盘恢复期间，客户端是否能够保持本地盘的逻辑存在并在恢复后继续读写。

本阶段不修改协议 wire format，不新增用户可配置的自动重连开关，也不在 Tauri 中重新实现一套网络会话和重连机制。实现应复用 `network-core` 已有的 `GatewayRuntime`、`ReconnectSession`、`DiskSession` 以及现有 `auth -> open -> describe` 流程。

## 1. 目标要求

### 1.1 所有 Tauri 网络盘默认自动重连

- Tauri 创建网络盘 `DiskSession` 时，统一使用自动重连构造路径，直接传入 `reconnect=true` 或等价语义。
- 不在网络盘配置、`.yumedisk` 文件或 UI 中增加 `auto_reconnect`、`reconnect` 等用户选项。Tauri 的产品语义是所有网络盘都自动重连。
- 文件盘、内存盘不进入这套网络重连流程；非网络介质的行为保持当前实现。
- 自动重连是逻辑 session 的生命周期能力，不是某个 UI 操作的临时选项，也不是一次重扫任务的附带行为。

### 1.2 可恢复断线期间保持逻辑磁盘存在

- TCP 断开、连接建立暂时失败、心跳发现物理连接失效、TLS I/O 中断等可恢复通信故障，不能立即把网络盘标记为无效。
- 已挂载的网络盘在恢复期间继续保持 `mounted` 主状态，保留当前 Backend target、`NetworkMedia` 和逻辑盘标识。
- 未挂载但仍有 live session 的网络盘在恢复期间继续保持 `unmounted` 主状态，不能因为物理连接断开而被错误重置为无效。
- `target_id`、逻辑盘配置和用户看到的磁盘卡片不能因为一次可恢复断线被清除。
- 恢复期间不要求系统盘继续完成新的远端操作，但要求本地盘对象和挂载关系不被错误拆除。

### 1.3 挂起并恢复业务 I/O

- 断线前已经提交但尚未完成的读写任务，进入逻辑 session 的可控等待状态，不直接向 Backend 返回普通网络错误。
- 断线期间到达的新读写请求也应通过 availability gate 等待恢复；不能绕过逻辑 session 直接使用已失效的物理连接。
- 网络恢复后，挂起的请求使用新的物理连接和新的 session 继续执行；恢复后的新请求不能无约束地越过仍需保持顺序的旧写请求。
- 用户拔出、删除或退出 Tauri 时，所有挂起请求必须被明确取消并唤醒，不能为了等待自动重连而阻塞关闭流程。
- 无协议去重能力时，只对当前已有的幂等语义进行有限重试。固定 offset 覆盖写可以重发同一 offset 和同一 payload，但不能把这套机制宣称为通用 exactly-once。

### 1.4 完整执行重新认证和开盘

每次重建物理连接后，对每个仍需恢复的逻辑网络盘重新执行完整流程：

```text
建立 TCP/TLS 连接
-> AuthStart
-> AuthFinish
-> SessionOpen
-> SessionDescribe
-> 校验容量与只读属性
-> 原子替换逻辑 session 的物理绑定
-> 唤醒等待中的业务 I/O
```

- 旧 TCP、旧 TLS 状态、旧 `auth_id`、旧 `session_id` 不得跨物理连接复用。
- `SessionOpen` 成功后仍必须执行 `SessionDescribe`，不能只凭 open 成功就恢复数据面。
- 服务端重启导致 `backend_id` 变化时，只要逻辑盘对应的 `remote_disk_id`、容量和只读属性仍符合预期，就允许恢复。
- `backend_id` 是当前服务端实例或后端实现的运行身份，不得被当作跨服务端重启稳定的逻辑盘身份。

### 1.5 明确区分恢复故障和终态故障

- 可恢复连接故障进入重连流程，并保持逻辑盘和本地 target。
- 认证凭据无效、协议帧损坏、协议状态不可恢复、盘元数据不一致和明确的 session close 进入终态处理，最终可以显示为 `invalid`。
- 用户主动拔出、删除和退出属于取消/关闭流程，不得被当作网络故障重新拉起连接。
- 终态判定按逻辑盘隔离；某一个网络盘的认证失败或元数据变化不能无依据地让同一 `server_url` 下的其他逻辑盘一起失效。
- 故障分类应使用现有类型化错误和明确状态，不依赖错误字符串匹配。

### 1.6 增加“重连中”临时状态指示

- 磁盘卡片主状态仍只有三种：`已挂载`、`未挂载`、`无效`。
- “重连中”不是第四种 `DiskStatus`，而是每个网络磁盘卡片右上角的临时 badge。
- badge 固定显示在当前卡片右上角 badge 区的最前面，顺序为：

  ```text
  重连中 -> 自动挂载 -> 缓存中 -> 已挂载/未挂载/无效
  ```

- 已挂载盘显示“重连中”时，主状态仍显示“已挂载”；未挂载但仍有 live session 的盘同理保留“未挂载”。
- 进入终态无效、用户拔出、删除或 Tauri 退出后，必须清除“重连中”显示。
- “缓存中”继续表示当前实现的 `cacheBusy` 运行态，不在本阶段重新解释为 `cacheEnabled`，也不与“重连中”合并。

### 1.7 保持协议和现有模块边界

- 不修改协议命令、字段、状态码、帧格式或服务端恢复握手。
- 不在 Tauri 中复制 `network-core` 的 transport、auth、open、describe 或 reconnect worker。
- 服务端继续使用现有 gateway/whole、transport、session 和 backend 模块；本阶段服务端主要作为真实断线和重启验证对象。
- 只在必要时补充服务端已有模块的兼容性修复，不另造一套只服务于 Tauri 的服务端桥接层。

## 2. 当前现状

### 2.1 Tauri 运行态和持久化状态

- `NetworkClientState` 是 Tauri 网络运行态的主要持有者，负责连接获取、已打开网络 session 和连接相关生命周期。
- 连接池按规范化后的 `server_url` 复用物理连接资源；同一服务端上的多个逻辑盘不能各自无约束地创建重复物理连接。
- `opened_sessions` 保存当前进程中的网络盘 session 记录，`NetworkMedia` 持有实际用于 Backend I/O 的 `DiskSession`。
- `DiskRuntime` 是持久化磁盘配置和运行态快照的承载对象，不应保存不可持久化的物理连接、TLS 状态或重连 worker。
- `DiskRuntime` 的持久化配置表达“启动后希望恢复什么”，不能把瞬时的连接在线状态、generation 或 `reconnecting` 写入 `.yumedisk`。

### 2.2 当前网络开盘入口

- `windows/tauri-client/src-tauri/src/network/gateway_ops.rs` 的 `open_session` 当前执行 `SessionOpen` 后调用普通 `DiskSession::new`。
- 这个入口尚未把 Tauri 网络盘统一接入 `DiskSession::new_with_auto_reconnect` 或同等的 runtime 注册路径。
- 当前 Tauri 的连接池、session 保存和 Backend 组装仍以一次物理连接可用为前提，断线后的逻辑 session 不能自动换绑到新连接。
- `network-core` 已经存在可复用的 `GatewayRuntime`、`ReconnectSession`、自动重连 `DiskSession` 和恢复期间的 availability gate；本阶段应把 Tauri 接到这些现成模块上。

### 2.3 当前断线收束行为

- 当前 connection lost 会通过网络事件和 event reconciler 进入 session/runtime invalidation 流程。
- invalidation 后可能清理 Backend target、清除网络 media 或把磁盘回退为不可用，导致用户看到网络未连接或磁盘被拔出。
- 当前 rescan 是对运行时磁盘列表的重扫和重新解析，不应直接当作正常自动重连的入口；重扫可能使已挂载盘回到 `unmounted`，需要在新方案中与恢复流程隔离。
- 当前实现还没有对“可恢复物理连接故障”和“协议不可恢复错误”建立 Tauri 侧完整的分流。

### 2.4 当前前端卡片模型

- `DiskStatus` 目前只有 `unmounted | mounted | invalid`。
- `HomeDiskListItem` 当前包含 `autoMount`、`cacheBusy`、`status`、`online`、`targetId` 等字段，但没有 `reconnecting` 字段。
- `DiskCard.vue` 的右上角 `.disk-card__badges` 当前依次渲染 `自动挂载`、`缓存中` 和主状态 badge。
- `.disk-card__badges` 当前位于卡片右上角，使用现有的间距、颜色和 badge 样式；“重连中”应沿用这套 UI 结构，不新增独立浮层或第四种主状态。
- `online === false` 不能直接等价推导为“重连中”，因为离线可能代表终态失效、未建立 session 或用户主动关闭。

### 2.5 network-core 的可复用运行时能力

- `GatewayRuntime` 按服务端连接归属物理连接、generation、唯一重连 worker 和多个逻辑 session。
- `GatewayConnection` 代表单次物理连接生命周期；旧 connection 关闭后，恢复流程应创建新的 connection，而不是复用旧 socket 或旧 TLS 状态。
- `ReconnectSession` 保存逻辑盘恢复所需的认证材料、期望元数据、当前物理绑定和等待中的 I/O 状态。
- 自动重连流程已经具备重新 auth、open、describe、元数据校验、替换 binding 和唤醒等待者的设计基础。
- runtime 需要继续保证同一个 `server_url` 只有一个重连推进者；Tauri 不能在外部再启动第二套 reconnect worker。

### 2.6 服务端现状和本阶段验证边界

- 服务端已有统一的 gateway/whole、transport、session 和 backend 处理链，协议不需要为客户端重连增加特殊命令。
- 服务端重启后可能生成新的 `backend_id`，恢复验证必须确认客户端按逻辑盘标识和描述元数据处理，而不是硬编码旧 backend 身份。
- 服务端旧 session 可能要等 watchdog 或连接清理逻辑释放，因此新连接上的 `SessionOpen` 暂时拒绝应按恢复阶段的可重试条件处理。
- 本阶段测试服务端可以使用 `linux_server-root` 公网 Linux 服务端，也可以使用 PVE 上的本地 whole server；本地 server 验证固定在 PVE 上进行，不把本机自连结果当作最终联调证据。

## 3. 工作内容

### 3.1 将 Tauri 网络开盘接入自动重连构造路径

- 修改 Tauri 网络开盘的唯一入口，使所有网络盘创建 `DiskSession` 时直接启用自动重连。
- 保证初次 `auth -> open -> describe` 和断线后的恢复流程复用同一套 `network-core` API，不在 Tauri 添加平行实现。
- 为每个逻辑网络盘保存恢复所需的最小认证材料和期望描述信息，避免保存旧 `auth_id`、旧 `session_id` 或完整明文领盘码副本。
- 检查预览、导入、自动挂载、手动挂载和启动恢复等其他网络 session 创建入口，确保没有遗漏普通 `DiskSession::new` 的生产路径。
- 明确临时 preview session、已打开的正式 session 和被删除/拔出的 session 的生命周期，不能让预览对象意外注册成可自动重连盘。

### 3.2 在 Tauri 连接池中复用 GatewayRuntime

- 以规范化 `server_url` 为物理 runtime 归属，同一服务端的多个网络盘共享一个 `GatewayRuntime`。
- 一个 runtime 只允许一个 reconnect worker，多个逻辑盘只注册到该 worker 统一推进的恢复流程。
- 恢复期间逐盘执行 auth/open/describe，但保留同一 runtime 的控制 lane 和 auth/open 互斥语义。
- 以 connection generation 隔离旧 connection 的 disconnect、迟到 response 和诊断事件，旧事件不得覆盖新连接状态。
- 在 runtime 或逻辑 session 层提供 Tauri 读取恢复状态的明确接口，避免 Tauri 自己镜像维护第二份连接状态机。

### 3.3 修改断线事件分流和 event reconciler

- 检查 connection lost、heartbeat timeout、transport error、protocol error、auth failure、session close 等事件的来源和当前收束路径。
- 可恢复故障只把逻辑 session 置为 recovering/reconnecting，不能触发 Backend target 删除和网络盘 invalidation。
- 终态错误仍按当前规则收束为 `invalid`，清除重连展示，并释放不再可用的 NetworkMedia/session。
- 用户主动拔出、删除、应用退出必须在更高优先级的 closing/cancel 分支中处理，禁止被稍后到达的 reconnect 事件重新拉起。
- 重扫流程只刷新运行态快照，不抢占或重置正在恢复的逻辑 session；如确实需要共用底层查询，必须明确唯一状态入口和 generation 边界。

### 3.4 保持 NetworkMedia、Backend target 和读写链

- 断线期间保留已挂载盘的 Backend target 和 `NetworkMedia`，不把可恢复断线转换为拔出动作。
- `NetworkMedia` 的读写必须通过 `DiskSession` availability gate 获取当前有效 binding；不得缓存旧 `GatewayConnection` 后绕过 gate。
- cache flush、后台回写、直接读写和其他网络数据路径都必须遵守同一可用性闸口，不能只有前台 read/write 支持挂起。
- 新物理 binding 准备完成后，原子替换逻辑 session 的连接和 session 标识，再唤醒等待 I/O；替换过程中不能让读写看到半更新的 connection/session 组合。
- 关闭流程先让逻辑 session 进入 closing，唤醒并取消挂起操作，再清理 Backend target，避免关闭动作无限等待远端恢复。
- 检查 BackendRust、network media 和 Tauri host 的锁边界，不能在共享锁内执行可能阻塞的网络 I/O、重连等待或外部回调。

### 3.5 处理重连期间的状态和元数据

- 为每个逻辑网络盘建立可从底层 runtime 读取的临时 reconnecting 状态。
- 建议至少区分 online、recovering、terminal、closing 的内部语义，但不要把这些内部阶段全部泄漏为 UI 主状态。
- 恢复成功后更新当前 live metadata；`disk_size_bytes`、`read_only` 等稳定属性必须与原盘校验。
- `backend_id` 变化本身不判错；`remote_disk_id` 用于识别逻辑盘，不能把恢复后的自身 backend 当成重复盘。
- 元数据校验失败进入 invalid，并记录可供 UI 展示的明确原因；不能继续用旧 metadata 强行恢复读写。
- `reconnecting` 只存在于 live runtime 或前端展示 DTO，不写入磁盘配置，不参与自动挂载配置统计。

### 3.6 增加前端“重连中” badge

- 在后端返回的主页磁盘快照中增加 `reconnecting` 展示字段，或通过唯一状态映射接口提供该字段。
- 非网络盘固定为 `false`；网络盘是否重连中必须由后端运行态提供，前端不得仅凭 `online` 或主状态猜测。
- 在 `DiskCard.vue` 的现有 badge 区最前面增加“重连中”，保持现有右上角定位和 gap 规则。
- 增加对应的样式类，颜色应表达临时恢复状态并与自动挂载、缓存中、主状态区分；不引入新的卡片主状态颜色体系。
- 重连中期间主状态标签保持三态语义，不能显示成“重连中”替代“已挂载/未挂载”。
- 重新打开窗口或收到新的后端快照时，badge 必须反映实际 runtime 状态，不能依赖上一次前端本地缓存。
- 检查卡片操作按钮：重连期间的挂载、拔出、删除、编辑哪些允许、哪些禁用，必须由后端生命周期语义统一决定，前端只展示后端返回结果。

### 3.7 补齐自动化测试和生命周期竞态测试

- 覆盖所有 Tauri 网络 session 创建入口都启用自动重连。
- 覆盖同一 `server_url` 多个网络盘只共享一个 GatewayRuntime 和一个 reconnect worker。
- 覆盖不同 `server_url` 的网络盘恢复相互隔离。
- 覆盖已挂载盘断线期间保持 `mounted`、target 和 NetworkMedia。
- 覆盖未挂载但保留 live session 的盘断线期间保持 `unmounted`。
- 覆盖服务端重启后重新 auth/open/describe，且 `backend_id` 变化不导致无效。
- 覆盖断线期间读写等待、恢复后继续完成、固定 offset 写重试和关闭唤醒。
- 覆盖 cache flush 与直通 I/O 都遵守 availability gate。
- 覆盖恢复中拔出、删除和退出 Tauri，确认不会在取消后再次自动挂载或重新创建 session。
- 覆盖认证失败、协议终态、元数据不一致进入 `invalid`，并清除 `reconnecting`。
- 覆盖旧 generation 的断开事件和迟到回应不能关闭或覆盖新 generation。
- 覆盖 UI DTO 的 badge 顺序、主状态三态保持和非网络盘不显示重连中。

### 3.8 更新必要的正式文档和进度

- 实现收束后，把已经验证的稳定行为归档到当天 `docs/progress/YYYY-MM-DD.md`。
- 如果运行时结构、连接复用边界或状态归属发生变化，同步检查 `docs/development/runtime-structure.md` 和相关正式项目文档。
- TODO 只保留未完成工作；已完成项不回填为历史过程，避免形成第二份状态来源。
- 每个稳定子步骤完成后检查 `.gitignore`、构建产物和临时联调文件，再按仓库工作流提交。

## 4. 实现细节

### 4.1 推荐对象关系

```text
NetworkClientState
├─ GatewayRuntime(server_url)
│  ├─ 当前物理 GatewayConnection
│  ├─ connection generation
│  ├─ 唯一 reconnect worker
│  └─ auth/open 控制 lane
├─ opened_sessions
│  └─ 逻辑网络盘 session 注册
├─ NetworkMedia
│  └─ 可替换 DiskSession binding
└─ DiskRuntime
   └─ 持久化配置和 Backend target 关联
```

- `GatewayConnection` 只负责单次物理连接生命周期，不承接跨连接的逻辑盘身份。
- `GatewayRuntime` 是按 `server_url` 复用物理连接和重连推进权的唯一 owner。
- `ReconnectSession` 是逻辑盘跨物理连接存活的 owner，持有恢复材料、期望 metadata、当前 binding、状态和挂起 I/O 协作对象。
- `NetworkMedia` 只使用逻辑 session 的有效操作面，不自己启动重连 worker 或维护第二套 session 状态机。
- `DiskRuntime` 只保存可持久化配置和当前 Backend 关联，不保存 socket、TLS、worker handle 或 `reconnecting`。

### 4.2 连接恢复时序

1. 物理连接 owner 发现连接关闭或收到可恢复的 transport/heartbeat 故障。
2. 当前 generation 的 connection 完成 pending 请求收束并停止 reader、heartbeat、writer；旧事件只能清理旧资源。
3. runtime 进入 recovering，逻辑 session 进入 reconnecting，但已挂载盘和未挂载 live session 的主状态保持不变。
4. 唯一 reconnect worker 按退避策略建立新物理连接。
5. 新连接完成基础 reader、heartbeat、writer 和控制 lane 初始化。
6. 对待恢复逻辑盘逐个执行 `AuthStart -> AuthFinish -> SessionOpen -> SessionDescribe`。
7. 如果服务端仍在清理旧 session，恢复阶段的临时 open reject 进入有限退避重试；不能直接变成 invalid。
8. 校验 `remote_disk_id`、容量和只读属性，确认新描述仍然对应原逻辑盘。
9. 原子替换 session binding 和 generation，清除 reconnecting，唤醒 availability gate。
10. 让等待中的读写继续推进；已经恢复的盘不必等待同一服务端的其他盘全部完成。

### 4.3 请求、响应和顺序

- 物理 pending 表不能跨 connection 直接迁移；跨连接迁移的是逻辑操作参数和重试语义。
- ReadAt 保存 offset、length 和目标缓冲区的逻辑上下文，恢复后使用新 session 重试。
- WriteAt 保存 offset 和完整 payload；已知结果不确定的固定 offset 写可以按当前协议语义重发。
- response 必须同时检查 request correlation、generation 和 session binding；旧连接迟到 response 不能完成新连接请求。
- 每个逻辑盘的写入顺序必须有唯一控制点，避免恢复重发的旧写越过恢复后的新写。
- 队列和等待者必须有界；满载时施加背压，不通过无限增加 payload 内存掩盖服务端或网络不可用。
- 队列 owner 负责锁和一致性，锁内只做状态快照和队列操作，锁外执行网络 I/O 或可能重入的外部调用。

### 4.4 状态到前端 DTO 的映射

内部状态和卡片展示应保持分层：

| 内部事实 | 卡片主状态 | `reconnecting` badge |
| --- | --- | --- |
| 物理连接在线、已挂载 | 已挂载 | 否 |
| 可恢复断线、原盘已挂载 | 已挂载 | 是 |
| 物理连接在线、未挂载但 live session 存在 | 未挂载 | 否 |
| 可恢复断线、未挂载但 live session 存在 | 未挂载 | 是 |
| 明确协议/认证/metadata 终态 | 无效 | 否 |
| 用户拔出、删除或关闭后 | 按最终结果 | 否 |

- `online` 可以继续作为底层快照字段，但不能作为 UI 的重连判定唯一依据。
- 后端生成完整 `HomeDiskListItem`，前端只做展示映射，不长期缓存并自行演化 reconnecting。
- 重连过程中主状态和 target 保持不变的前提是后端 runtime 仍保有真实对象；不能只在 UI 里伪造一个 badge。

### 4.5 关闭、删除和拔出优先级

- `Closing` 优先级高于 `Reconnecting`，一旦进入 closing，禁止新的连接建立、auth、open 和 I/O 入队。
- 拔出时先通知逻辑 session 取消等待者并阻止重连，再执行 Backend target 清理。
- 删除时先从运行态 catalog 移除并持久化删除意图，再关闭 session 和 target；延迟撤销窗口不能让重连 worker重新注册已删除盘。
- Tauri 退出时先停止 reconnect worker 和 network session，再收束 Backend；不能依赖进程强杀回收线程。
- 所有 worker 都必须有明确停止通知、等待唤醒和确定性退出路径；不使用无界 join。

## 5. 问题约束

### 5.1 协议和身份约束

- 不改协议，不增加“恢复 session”专用命令。
- 恢复必须重新 auth 和 open；旧 `auth_id`、旧 `session_id` 不跨物理连接使用。
- `backend_id` 变化不是单独的失败条件；必须使用 `remote_disk_id` 加上容量、只读属性等元数据确认逻辑盘一致性。
- 同一 `server_url` 下多个逻辑盘可以有不同当前状态，但共享物理 runtime 和唯一重连推进权。
- 认证失败和协议不可恢复错误不能无限重试；恢复重试只覆盖明确的可恢复连接故障和旧 session 清理窗口。

### 5.2 状态和生命周期约束

- `DiskStatus` 不扩展为第四种“重连中”；重连是临时 badge 字段。
- `reconnecting` 不写入 `.yumedisk`，不参与自动挂载配置，不跨进程恢复。
- 不用 `online === false`、是否有 target 或 UI 本地变量单独推导重连状态。
- 不把临时连接断开清理成 invalid，再试图通过重扫恢复；网络恢复入口必须是逻辑 session 的 reconnect 流程。
- 不允许一个逻辑盘同时被多个重连 worker 或多个 generation 推进。
- 删除、拔出和退出的取消语义优先于网络恢复，取消完成后迟到的 reconnect 事件必须被忽略。

### 5.3 I/O 和并发约束

- 网络 I/O、重连等待、服务端调用和外部回调不得放在 Tauri 共享锁内。
- cache flush、后台任务、读写请求必须统一经过 availability gate，不能存在绕过重连状态的隐藏路径。
- 物理 frame 仍然不可中断；本阶段的并行只体现在逻辑处理和等待关系上，不改变 network-core 当前 frame 完整性和 writer 优先级约束。
- 不能把现有同步 API 的等待包装成无限阻塞；必须能被 close/cancel 唤醒。
- 不通过第二套 Tauri 专属请求队列、连接池或状态机解决已有 network-core 能力覆盖的问题。

### 5.4 UI 约束

- 遵循 `docs/projects/tauri-client/ui-design.md` 和 Element Plus 约束，复用当前卡片 badge 结构和样式变量。
- “重连中”只作为右上角小状态指示，不改变卡片主状态，不新增独立对话框或主页面大型面板。
- UI 读取后端快照，不复制真实 session、target、online 或 reconnecting 状态。
- 状态文本、颜色、按钮可用性必须在窄窗口和长磁盘名下保持不重叠、不溢出。

### 5.5 联调环境约束

- PVE Win10 主机为 `pve-2500k-scnc-vm_win10`，通过 `lp.staticplant.top` 访问其开放端口。
- 公网 Linux 服务端为 `linux_server-root`，可用服务端端口范围以联调文档为准；当前公网客户端入口需先探测实际 listener，不能假定端口状态。
- PVE 本地 whole server 验证必须在 PVE 上执行，不以本机启动 server 替代。
- 需要常驻的 Tauri、gateway、whole、storer 和测试服务使用交互式终端；一次性查询和校验才使用 execute 命令。
- PVE Win10 上使用预装 Conda 前，先确认环境并切换到 `conda 0`，不得直接修改 `base`。
- 文件分发和结果回传必须校验 HTTP 状态、文件大小和 SHA-256，避免使用旧构建产物造成错误结论。

## 6. 开发原则

本阶段严格遵循 `docs/development/development-principles.md`、`docs/development/runtime-structure.md` 和 `docs/development/workflow.md`。以下原则是本 TODO 的实现约束，不是可选建议。

### 6.1 极简核心原则

- 先完成 Tauri 网络盘“断线保持逻辑存在、服务恢复后继续读写”的最小闭环，再补充诊断细节和更多 UI 状态。
- 所有网络盘统一自动重连，因此不增加一套用户配置和多模式分支。
- 优先调用 `network-core` 已有的 GatewayRuntime、ReconnectSession、DiskSession 和 auth/open/describe API。
- 只有在现有接口确实无法表达 Tauri 生命周期时，才收紧或扩展一个明确的公共入口；不在 Tauri 外面包一层等价桥接。

### 6.2 激进更新与删除优先

- 可恢复断线的旧 invalidation 分支如果阻碍逻辑恢复，应直接替换为明确的故障分流，不保留双轨行为。
- 不保留“旧连接失效后重扫”和“新逻辑 session 自动重连”两套长期恢复入口。
- 删除重复的 Tauri reconnect worker、重复 session 状态、旧桥接和只为兼容历史逻辑存在的分支。
- 新增结构前先确认能否通过删除旧清理路径、统一状态 owner 和复用 network-core 直接收束。

### 6.3 单一真实来源

- 物理连接和 connection generation 的真实来源是 `GatewayRuntime`。
- 逻辑盘恢复状态、binding、等待 I/O 和取消语义的真实来源是 `ReconnectSession`/`DiskSession`。
- Tauri 的 `NetworkClientState` 负责持有和装配，不复制一份 reconnect 状态机。
- `DiskRuntime` 负责持久化配置和 Backend 关联，不保存 live connection 或临时 reconnecting。
- 前端 `HomeDiskListItem` 是后端快照 DTO，不在 Vue 中自行推导“重连中”。

### 6.4 边界闸口

- connection lost 的 recoverable/terminal 分类必须在网络事件进入 Tauri 状态收束的唯一边界完成。
- 所有业务 I/O 必须在 `DiskSession` 的 availability gate 获取有效 binding。
- 所有 auth/open/describe 恢复调用必须经过 network-core 的控制 lane 和互斥语义。
- `backend_id` 变化、metadata 一致性和 logical disk identity 的组合校验必须在恢复完成前集中处理。
- 关闭、删除、拔出必须在进入 reconnect 流程前设置唯一的 closing/cancel 闸口。

### 6.5 结构重构与运行时结构

- 如果 Tauri 网络模块出现连接获取、session 保存、事件收束和 UI 状态映射职责混杂，应按“底层 network-core 能力、中层 Tauri session/runtime 适配、上层业务编排”拆分。
- `GatewayRuntime` 作为常驻 worker owner 时，必须明确 stop 条件、唤醒路径、每轮单步推进语义和资源释放。
- 队列接口名必须准确表达 `poll/pop/take` 单步语义或 `drain/reap/sync` 批量语义；不允许底层接口名看似单步却偷偷 drain。
- 不在共享锁内执行外部 I/O、阻塞等待、通知回调或可能重入的逻辑。
- 如果同一语义前缀的文件在 Tauri 网络模块中持续扩张，按仓库开发原则收成多层目录，不用文件名前缀长期模拟模块边界。

### 6.6 测试覆盖和文档跟随实现

- 新增重连状态、generation、取消和挂起 I/O 后，测试必须覆盖故障切换、状态竞争、资源释放、旧回应隔离和时序窗口，不只测试成功重连。
- 服务端重启、旧 session 清理、多个逻辑盘复用、cache flush 和 UI badge 都必须有对应验证。
- 代码行为变化后同步更新正式文档和 progress，删除过时的旧状态描述。
- 每个可交付子步骤完成后按工作流检查忽略项并提交；TODO 只保留未完成工作。

## 7. 测试和联调说明

### 7.1 测试对象和职责

本阶段固定测试对象如下：

```text
pve-2500k-scnc-vm_win10
  Tauri client、自动挂载、真实 Backend target、UI 窗口和截图

linux_server-root
  公网 gateway/whole 服务端、停止/启动/重启和旧 session 清理

pve-2500k-scnc-vm_win10 上的本地 whole server
  PVE 内网本地服务端对照验证
```

- 本机只负责构建、产物分发、下载回传结果和分析，不作为本阶段本地 server 的最终验收主机。
- Tauri 不依赖 UI 手动添加或挂载网络盘；测试前直接修改 PVE 用户家目录下的 `.yumedisk`，写入目标服务器和自动挂载配置。
- 配置完成后，测试过程主要通过启动 Tauri、关闭 Tauri、停止服务端和重新启动服务端来驱动场景。

### 7.2 产物准备和启动顺序

1. 在本机构建 `tauri-client`，确认使用当前提交的产物。
2. 计算构建产物 SHA-256，并通过联调文档规定的 HTTP 分发入口传到 PVE。
3. PVE 下载后再次校验 SHA-256，确认不是旧版本或错误目录下的文件。
4. 在 PVE 用户家目录的 `.yumedisk` 中配置一个或多个网络盘，并将自动挂载设为开启。
5. 按联调文档确认 PVE 的 Conda 环境为 `0`；需要运行脚本时使用该环境，不直接修改 `base`。
6. 使用交互式终端启动服务端并保持常驻。
7. 启动 Tauri，确认进程已存在、窗口可打开、网络盘按配置自动挂载，并记录启动后的初始截图。
8. 测试结束后先关闭 Tauri 和服务端交互终端，清理遗留测试进程，但不能误杀 MCP runner 或文件分发服务。

### 7.3 基础断线恢复场景

- Tauri 自动挂载一个网络盘，确认卡片显示“已挂载”。
- 在盘处于已挂载但无高负载时停止服务端，观察连接断开后卡片主状态是否仍为“已挂载”，右上角是否出现“重连中”。
- 在盘处于未挂载但 session 仍然由客户端保留时重复停止服务端，确认主状态保持“未挂载”而不是无效。
- 重新启动同一个服务端，等待客户端完成重新连接、auth、open、describe，确认“重连中”消失。
- 恢复后执行小文件读写或目录访问，确认读写恢复且盘符没有重新创建成另一个 target。
- 截取重连中的窗口和恢复后的窗口，确认 badge 位于右上角并且“重连中”在其他 badge 之前。

### 7.4 服务端重启和 backend_id 变化

- 每轮服务端重启前记录服务端实例信息和客户端当前 `remote_disk_id`、容量、只读属性。
- 停止服务端后等待客户端进入 reconnecting，再重新启动服务端。
- 重新连接后确认客户端重新执行完整 `auth -> open -> describe`，而不是只探测 TCP 或复用旧 session。
- 记录恢复前后的 `backend_id`；如果发生变化，只要逻辑盘 ID 和稳定 metadata 一致，客户端不得判为 invalid。
- 如果 `remote_disk_id`、容量或只读属性发生不一致，必须进入 invalid，并确认 UI 清除“重连中”。

### 7.5 读写和缓存场景

- 在网络盘中进行连续读写时停止服务端，确认正在等待的请求不立即转成普通业务失败。
- 服务端恢复后确认挂起读写能够继续；对写入结果使用 SHA-256 或固定内容校验，不只依据进程退出码。
- 覆盖 Tauri cache 路径，确认 cache flush、后台回写和新到达的 read/write 都经过同一个 availability gate。
- 测试恢复中关闭 Tauri、拔出和删除，确认所有等待操作被唤醒并收束，服务端恢复后不会重新把已取消的盘拉起。
- 同一个 `server_url` 配置多个网络盘，停止服务端后确认只创建一个物理重连流程，同时各盘按自身挂载状态独立显示和恢复。

### 7.6 UI 截图和结果回传

- PVE 上启动 Tauri 并打开主窗口，在以下时刻截图：
  - 初始自动挂载完成；
  - 服务端停止后显示“重连中”；
  - 服务端恢复后 badge 消失；
  - 终态错误显示“无效”。
- 截图保存到 PVE 明确的结果目录，回传前确认文件完整性。
- PVE 回传文件使用交互式终端启动：

  ```powershell
  python -m http.server 10402 --bind 0.0.0.0
  ```

- 本机通过 `http://sxjc1.staticplant.top:10402/<path>` 获取截图或测试结果。
- 回传后在本机查看图片，检查右上角 badge 顺序、主状态文本、窗口是否卡住和是否发生布局重叠。
- 测试结果文件同样需要校验大小和 SHA-256；HTTP 200 不能单独证明下载的是正确文件。

### 7.7 必须收集的验证证据

- Tauri 版本、构建提交、构建产物 SHA-256。
- PVE `.yumedisk` 中本轮使用的脱敏配置摘要和自动挂载结果。
- 服务端启动、停止、重新启动时间线以及实际监听端口。
- 客户端断线、进入 reconnecting、重新 auth/open/describe、恢复 online 的时间线。
- 每个逻辑盘的主状态、reconnecting badge、target_id 和恢复前后 `remote_disk_id`/`backend_id`。
- 读写请求在断线期间的等待、恢复后的完成结果和内容哈希。
- 重连期间拔出、删除、关闭 Tauri 的退出码、剩余进程和 target 清理结果。
- PVE 窗口截图及回传后的本地 SHA-256。

### 7.8 通过标准

- Tauri 所有网络盘无需额外配置即可自动重连。
- 可恢复断线期间，已挂载盘仍显示“已挂载”并保留 target，未挂载 live session 盘仍显示“未挂载”。
- 可恢复断线期间卡片右上角显示“重连中”，且恢复成功或终态收束后准确消失。
- 服务端重启后客户端重新完成 auth/open/describe，`backend_id` 变化不导致误判无效。
- 挂起的读写和缓存路径在服务恢复后按规则继续，内容校验一致。
- 用户关闭、拔出、删除和退出能够打断重连及挂起 I/O，不发生死锁、无限等待或取消后复活。
- 认证失败、协议终态和 metadata 不一致仍能进入无效状态，并且不会无限重试。
- 自动化测试、PVE 本地 whole server 验证和 Linux 公网服务端验证结果均已归档，构建产物和回传截图经过 SHA-256 校验。

