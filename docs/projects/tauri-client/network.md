# tauri-client 网络运行时

## 定位

本文档描述 `tauri-client` 当前网络盘实现。协议字段和 wire 语义以
`docs/protocols/network/` 为准；本文只规定客户端宿主的状态归属、业务入口、并发边界、故障分流和
清理顺序。

当前实现固定复用 `network_core::NetworkRuntime`。Tauri 不再维护第二套 connection pool、物理
connection 状态机或 auth/open 协议实现。

## 对象结构

```text
ClientState
  -> NetworkClientState
    -> NetworkRuntime
      -> endpoints[EndpointKey]
        -> GatewayRuntime
          -> physical connection generation
          -> ReconnectCoordinator
      -> matrix(endpoint <-> logical session <-> wire binding)
      -> logical sessions[LogicalSessionId]
    -> opened_sessions[(server_url, remote_disk_id)]
    -> drafts[draft_id]
    -> pending_rescan_keys[(server_url, remote_disk_id)]
    -> pending UI/reconcile signals
  -> BrowserImportPreviewState
    -> preview entries[*]
  -> DiskCatalog
    -> DiskRuntimeStore
  -> BackendRust
    -> managed disk
      -> NetworkMedia
        -> DiskSession
```

唯一状态归属如下：

- endpoint、物理 connection、generation、logical session、wire session binding、重连阶段和终态由
  `NetworkRuntime` 持有。
- `NetworkClientState` 只保存 Tauri 工作流所需的正式 session 句柄、draft、重扫预留和待消费信号。
- `DiskRuntimeStore` 保存本地盘配置、三态主状态和 Backend target 绑定，不持有 connection。
- `BrowserImportPreviewState` 保存确认前预览队列和临时 logical session。
- `NetworkMedia` 只在盘已挂载时存在，持有稳定的 `DiskSession`；物理 connection 切换对它透明。

## 身份与唯一性

固定身份如下：

- `EndpointKey`：规范化后的 `server_url`，即一个服务端 endpoint。
- `ConnectionGeneration`：同一 endpoint 每次物理连接的单调递增代次。
- `LogicalSessionId`：客户端逻辑盘会话的稳定身份，跨物理重连保持不变。
- wire session ID：服务端在某一 generation 内分配的临时绑定，不可跨 generation 当作身份。
- `local_disk_id`：本地盘卡片和 `DiskRuntime` 身份。
- `(server_url, remote_disk_id)`：远端盘唯一键。
- `(server_url, remote_backend_id)`：同一服务端上的后端存储唯一键。

客户端只接受带明确 scheme 和端口的 `zydn://`、`zydns://` URL。path、query、fragment、userinfo、
缺失 host 或端口在共享 `ServerUrl` 解析边界拒绝。明文与 TLS URL 是不同 endpoint；域名大小写等
可规范化差异不能制造第二个 endpoint。

重复检查集中在 `network/uniqueness.rs`，覆盖正式 `DiskRuntime`、已打开 session 和当前 draft。
`remote_backend_id` 只来自成功的 `SessionDescribe`，只存在于 session metadata，不写入持久化配置。

## NetworkRuntime 边界

### endpoint 获取

同一 `EndpointKey` 的首次 connect 只有一个推进者，其余调用等待该结果；不同 endpoint 可并行连接。
endpoint acquire 使用 RAII 租约，connect/auth/open 进行期间不能被空闲回收。没有正式、draft、预览、
待打开 session 或 active acquire 时，宿主可以回收 endpoint，回收同时关闭 `GatewayRuntime` 并删除
矩阵 endpoint。

Tauri 所有正式盘、draft 项和导入预览 session 都使用 `ReconnectPolicy::Auto`。一次性重扫只对
`Offline` endpoint 建立任务；`Online`、`Connecting`、`OneShotReconnecting`、
`AutoReconnecting` 和 `Closing` endpoint 在计划阶段直接跳过。添加或导入若遇到已有连接 owner，
则复用或等待该 owner，不能创建第二条 TCP。

### session 打开

统一打开顺序为：

```text
reserve LogicalSessionId
  -> acquire endpoint
  -> serialize endpoint control lane
  -> AuthStart/AuthFinish
  -> SessionOpen
  -> SessionDescribe
  -> register matrix binding(generation, wire session ID)
  -> publish logical session
```

任何步骤失败都撤销 pending logical session、关闭已经打开的 wire session，并在 endpoint 真正空闲时
回收 endpoint。应用 shutdown 开始后，进行中的打开不得再发布 session，迟到的 runtime 回调不得
重建矩阵状态。

### 自动重连

可恢复的 transport 断线执行以下流程：

```text
endpoint offline
  -> logical sessions enter waiting/retry phase
  -> one endpoint reconnect worker creates next generation
  -> each logical session repeats auth/open/describe
  -> validate metadata
  -> publish new wire binding
  -> wake blocked data I/O
```

断线期间 `NetworkMedia`、Backend target、Windows 盘符和未完成读写保持。`ReadAt`/`WriteAt` 在
availability gate 等待，不取消、不返回伪成功，也不由 Tauri 重建 target。协议拒绝、认证失败、
metadata 不匹配和明确 session 关闭进入终态，由事件 reconcile 唯一清理。

### notice 与关闭

`SessionCloseNotice` 和 `SessionDataChangedNotice` 先通过 endpoint generation 与 wire binding 反查
`LogicalSessionId`。旧 generation 或已经移除 binding 的迟到 notice 直接丢弃。

主动拔出、删除、draft/预览取消和应用退出通过 logical session 注销。session 先进入 closing 并阻止
新 I/O，再发送 `SessionCloseNotice`。该 close notice 使用 urgent 队列，并在同一个 1 秒总截止时间内
等待完整 frame 交给 socket；确认仅存在于主动 close 收束路径，不改变普通控制帧和数据热路径。当前
frame 仍不可中断，确认超时不能转成无界等待。

## Tauri 工作流

### 创建草稿

测试连接只 acquire endpoint，成功后立即释放 acquire 租约；若没有 draft/session 使用该 endpoint，
随后执行空闲回收。创建 draft 保存规范化 URL。添加临时盘在锁外调用统一 session 打开入口，拿到
`LogicalSessionId + DiskSession + SessionMetadata` 后，在短锁内再次执行远端盘键和 backend 键检查，
再提交 draft 项。

删除 draft 项和取消 draft 都注销其 logical session。提交 draft 时再次检查唯一性，先持久化正式
`DiskRuntime`，再把原 session 句柄从 draft 转移到 `opened_sessions`，不重新 auth/open，也不维护
第二份 session。

### 浏览器导入

浏览器导入仍使用独立 preview 栈。只有主窗口和 app session 都 ready 时才展示顶层项；隐藏项不会
抢先准备。

顶层 prepare 在锁外打开统一 logical session，成功后保存 remote disk ID 和 metadata。确认时在
唯一性闸口重新校验，写入并持久化 `DiskRuntime`，然后把同一个 session 转移到
`opened_sessions`。取消 ready preview 会注销该 logical session；取消 preparing preview 后，迟到
成功结果被识别为 discarded 并注销。prepare 自身失败不遗留 endpoint 或 session。

### 重扫

重扫分为提交阶段和后台 dispatcher：

1. 在短锁内收束已有 Backend/network 事件、扫描本地盘，并按规范化 endpoint 分组网络盘任务。
2. 跳过已在线、连接中、自动重连中或已有单次任务的 endpoint；其余 endpoint 以组为单位原子预留
   全部远端盘键，再交给独立 `yumedisk-runtime-rescan` dispatcher。
3. command 在计划成功提交后完成；`runtime-rescan-state-changed` 表示“已提交”，不冒充所有网络
   session 已完成。
4. dispatcher 为不同 endpoint 并行启动 worker；同一 endpoint 内按任务顺序观察 session。
5. 缺失或终态 session 通过 one-shot 初次连接入口打开，不复制协议流程；若 endpoint 在计划提交后
   被其他操作抢先连上，`NetworkRuntime` 复用该 owner 和物理连接。
6. 一个 endpoint 的全部候选完成后，按 fresh metadata 的 backend ID 做一次权威冲突裁决，再提交
   对应 `DiskRuntime` 和 session 变更。

同一 endpoint 同时只能有一个 pending rescan，计划内远端盘键必须全有或全无地预留。预留期间且尚无
opened session 的卡片显示“重连中”。dispatcher 使用唯一 RAII cleanup owner，正常完成、返回错误或
panic unwind 都只释放一次预留，避免旧任务误清后续任务。提交时重新核对当前
`local_disk_id + network key`；删除、替换或新 logical session 已经胜出的迟到结果只能关闭自己，不能
复活旧盘、覆盖新 session。shutdown 开始后的结果同样不得插入 session。

同一 `(server_url, remote_backend_id)` 的候选裁决固定为：单一候选保留；多个候选有只读盘时只保留
`local_disk_id` 最小的只读盘；没有只读盘时全部标记 backend 冲突。mounted runtime 只有继续复用
原 live session 时保持 mounted，fresh reopen 必须回到 unmounted，避免现有 `NetworkMedia` 继续绑定
旧 session。

### 挂载与自动挂载

手动挂载和自动挂载共用 `mount_network_disk`：读取 `opened_sessions`，用 `DiskSession` 和 metadata
构造 `NetworkMedia`，再创建 Backend target。恢复中的 auto session 返回稳定错误
`disk-reconnecting`，不删除 session、不把盘标为无效，也不等待到网络恢复。静态或终态 session 才
进入无效清理。

启动自动挂载保存待挂载 `local_disk_id` 集合。重扫提交完成并不清空该集合；后续
`network-runtime-changed` 刷新发现 session ready 后继续挂载，因此异步重扫不会让自动挂载永久错过。

### 拔出、删除与退出

- 拔出先从 Backend 移除 target 并释放 `NetworkMedia`，再注销 opened logical session，最后把
  `DiskRuntime` 置为 unmounted。
- 删除先处理 target，再注销匹配 logical session；迟到重扫通过盘键预留和提交校验不能复活它。
- 应用退出先标记 exiting，清空 Tauri 的 opened/draft/pending-rescan 状态，再调用
  `NetworkRuntime::close_all()` 唤醒等待 I/O、关闭 logical sessions 和 endpoints。

## 事件与 UI

`NetworkRuntime` 向 Tauri 只上报已经转换为 logical identity 的 `SessionTerminal` 和
`SessionDataChanged`。`PendingNetworkSignals` 去重暂存，后台 watcher 以批量收束方式处理当前积压：

- 可恢复 connection 变化只触发卡片刷新，不拔盘。
- terminal session 由 `event_reconciler` 校验 logical ID 后清理唯一匹配盘。
- data changed 通知 Backend 刷新对应 target。
- cache/media invalidation 与 network terminal 在同一 reconcile 闸口收束，避免重复清理。

磁盘主状态仍只有 `mounted`、`unmounted`、`invalid`。`reconnecting` 是卡片右上角辅助字段，只来自
该盘自己的 matrix logical-session 快照或 pending rescan 预留，不写入 `DiskRuntime`，也不能继承同
endpoint 其他盘的终态。重扫进行期间不再全局禁用添加、导入、挂载和删除；冲突由各自提交闸口按当前
事实裁决。

## 数据面与 transport

`NetworkMedia` 在真实容量边界上转发 `ReadAt`/`WriteAt`。`DiskSession` 吸收任意长度请求并在 wire
边界按协议上限拆片。只读路径直接访问 session；读写缓存路径由现有 cache 处理尾块、延迟 flush 和
cache busy 语义，重连不改变这些边界。

业务 transport 由单个 `yumedisk-network-io` owner 独占非阻塞 socket 与 TLS 状态，使用 `mio`
readiness 同时推进读写。physical writer 维护 heartbeat、urgent、normal 三个有界队列；当前完整帧
不可中断，下一帧按 heartbeat、urgent、normal 选择。TLS 使用显式 I/O pump，发送入队通过 `Waker`
唤醒 owner，不允许先排空普通发送队列再读 socket。

## 代码落点

- `windows/network-core/src/network_runtime.rs`：统一 endpoint、matrix 和 logical session 生命周期。
- `windows/network-core/src/matrix_runtime.rs`：endpoint/session/binding 状态与迟到 generation 校验。
- `windows/network-core/src/reconnectable_session.rs`：endpoint 自动重连和 logical session 恢复。
- `windows/tauri-client/src-tauri/src/state/network_client/`：Tauri session 句柄、draft、预留和信号。
- `windows/tauri-client/src-tauri/src/network/session_ops.rs`：Tauri 到 `NetworkRuntime` 的唯一 session 入口。
- `windows/tauri-client/src-tauri/src/network/draft_flow.rs`：创建草稿 prepare/commit/cleanup。
- `windows/tauri-client/src-tauri/src/network/runtime_flow/rescan/`：重扫计划、观察、裁决和提交。
- `windows/tauri-client/src-tauri/src/network/event_reconciler.rs`：terminal/data-changed/media 统一收束。
- `windows/tauri-client/src-tauri/src/browser_import_preview.rs`：导入 prepare、确认和取消编排。
- `windows/tauri-client/src/features/homeBootstrap/useHomeBootstrap.ts`：异步刷新和待完成自动挂载。

## 验证要求

修改本链路至少覆盖：同 endpoint 连接合并、不同 endpoint 并行、online/recovering endpoint 的
one-shot 复用、generation 迟到事件、acquire 与 idle release 竞争、shutdown 中 inflight open、重扫
重复预留、删除/shutdown 后迟到结果、添加与导入重复提交、恢复中手动挂载、自动挂载延后继续、
network-core/Tauri 全量测试、前端构建和 Tauri release 构建。
