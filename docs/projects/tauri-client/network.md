# tauri-client Client

## 定位

本文档描述 `tauri-client` 的正式 client 侧目标口径和当前最小闭环收口。

它承接 `docs/protocols/network` 没有定义的 client 侧内容，包括：

- `tauri-client` 的网络真状态边界
- 网络盘自动重连、可恢复断线和终态故障的分流
- browser import preview 的宿主真状态与确认链
- `DiskRuntime`、`disksession`、`NetworkMedia` 的职责划分
- 创建网络盘对话框的 draft 生命周期
- `remote_backend_id` 的唯一性口径
- `SessionDataChangedNotice` 的宿主处理策略
- 重扫、挂载、拔出、删除的当前宿主策略
- 故障与 connection cleanup 的当前实现口径

这里不重复定义协议字段和 wire 语义。

## 当前对象结构

`tauri-client` 侧固定收口为：

```text
ClientState
  -> BrowserImportPreviewState
    -> preview entries[*]
  -> NetworkClientState
    -> connection_pool[server_url]
    -> opened_sessions[(server_url, remote_disk_id)]
    -> drafts[draft_id]
  -> DiskCatalog
    -> DiskRuntimeStore
      -> DiskRuntime[*]
  -> BackendRust
    -> managed disk
```

挂载态下额外存在：

```text
DiskRuntime
  -> NetworkMedia
    -> DiskSession
    -> metadata(SessionDescribe)
```

关键边界如下：

- `BrowserImportPreviewState` 只持有浏览器导入预览队列、准备阶段状态和确认前临时 session
- `NetworkClientState` 持有 live connection、live `disksession` 和 draft
- `DiskRuntimeStore` 持有本地盘运行态，网络盘配置直接保存规范化 `server_url`
- `DiskRuntime` 只描述本地盘卡片与单盘持久化配置
- `NetworkMedia` 只在真正挂载到 `BackendRust` 时构造

正式网络盘的 `DiskSession` 默认启用自动重连。物理连接是短生命周期资源，逻辑
`DiskSession` 才是网络盘 I/O 和恢复的稳定入口。

## 命名与唯一键

固定命名如下：

- `appsession`
  - 本机 `BackendRust + KMDF` 会话
- `connection`
  - 一条 `client-gateway` 业务连接
- `disksession`
  - 一条已打开的网络盘会话
- `local_disk_id`
  - 本地盘卡片与 `DiskRuntime` 标识
- `server_url`
  - `zydn://host:port` 或 `zydns://host:port` 形式的服务器 URL
- `remote_disk_id`
  - 远端网盘标识
- `remote_backend_id`
  - 最近一次成功 `SessionDescribe` 获得的 backend 身份
- `auth_material`
  - 当前最小闭环直接保存原始 `claim_code`

当前重复拒绝固定为两个条件：

- `(server_url, remote_disk_id)` 相同
- `(server_url, remote_backend_id)` 相同

### `server_url` 的当前真状态边界

客户端只接受以下形式：

- `zydn://domain:port`
- `zydn://ipv4:port`
- `zydn://[ipv6]:port`
- 对应的 `zydns://...` 形式

`zydn` 表示客户端选择明文，`zydns` 表示客户端要求 TLS。path、query、fragment、userinfo、缺失 host 或缺失 port 都在输入边界直接拒绝。客户端在 TCP 建连后按 scheme 选择 bootstrap：`zydn` 直接发送 Hello，`zydns` 先完成 TLS 握手再发送 Hello。Hello 请求和成功响应 body 固定为空，不再解析或协商 TLS capability。

draft、browser import、restore 和 rescan 都先通过共享 `ServerUrl` 解析器，后续只传递规范化 `scheme://authority`。connection pool 以该规范化字符串为键，因此同 host/port 的 `zydn` 与 `zydns` 一定进入不同 connection；域名大小写差异不会制造第二条 connection。

直接结果：

- 不允许重复添加同一远端盘
- 不允许同时添加同一 backend 的 `rw` 和 `ro`
- 不允许同时添加同一 backend 的多个 `ro`
- 检查范围至少覆盖正式 `DiskRuntime` 和当前 draft 项
- `remote_backend_id` 只在完成 `SessionDescribe` 后才能参与判断

### `remote_backend_id` 的当前真状态边界

`remote_backend_id` 当前明确不属于 `DiskRuntime` 持久化模型。

它只存在于三处：

- draft 项的 `SessionMetadata`
- `opened_session` 的 `SessionMetadata`
- 网络重扫四段流水中的 staged candidate

当前固定不做：

- 写入 `DiskRuntime`
- 写入 `client_config`
- 回传前端展示
- 脱离 `SessionDescribe` 单独维护一份 backend 快照

## `NetworkClientState`

`NetworkClientState` 是 `tauri-client` 唯一网络真状态持有者，负责：

- 连接复用
- 已打开 `disksession` 复用
- draft 生命周期
- `SessionDataChangedNotice` / `SessionCloseNotice` / disconnect 收束
- `NetworkMedia` 终态错误失效队列
- 网络盘重扫任务汇总与分发
- 按 `server_url` 复用 `GatewayRuntime`，把同一服务端的逻辑 session 注册到同一个重连 owner

它固定是多 connection 全局协调层，不是单个 connection 管理器。

并发边界固定为：

- 每个 `server_url` 拥有独立执行 lane
- 不同 `server_url` 的建连、auth、open、读写、重扫、故障收束可并发推进
- 同一 `server_url` 内仍遵守单 connection 的 auth/open lane 互斥

这里固定的是“多 connection + 每 connection 独立 lane”的模型，不写死线程实现方式。

### 与共享 `network-core` 的适配边界

当前共享核心已经提供 `NetworkRuntime` 作为 host-independent 的 endpoint/session 入口：它统一连接复用、物理 generation、logical session、binding 矩阵以及自动重连协调。`GatewayRuntime` 只表示物理连接生命周期，逻辑 session 的恢复注册表和 worker 由 endpoint 级 `ReconnectCoordinator` 持有。

本 TODO 先完成 `rust-cli` 到该入口的迁移；Tauri 当前的 `NetworkClientState`、draft、rescan 和 UI event reconciler 仍按本项目自己的工作流运行，不在本阶段复制 rust-cli 的宿主代码。Tauri 现有的 `GatewayRuntime`/`DiskSession` 兼容构造入口会委托到同一个 coordinator，不会产生第二份 session 注册表或重连 worker；后续 Tauri 重构时应直接接入 `NetworkRuntime` 的公共入口和矩阵快照。

### 当前代码落点

当前实现已经按职责拆成以下几层：

- `src-tauri/src/state/browser_import_preview.rs`
  - browser import preview 栈、隐藏队列、prepare phase 与确认前临时 session
- `src-tauri/src/state/network_client/`
  - `mod.rs`
    - `NetworkClientState` 对外唯一真状态对象
  - `connection_pool.rs`
    - connection 复用与 idle cleanup 判定
  - `opened_sessions.rs`
    - live `disksession` 表
  - `drafts.rs`
    - draft 表与 `draft_id` 分配
  - `pending_events.rs`
    - `SessionDataChangedNotice` / `SessionCloseNotice` / disconnect / media invalidation 暂存队列
- `src-tauri/src/network/`
  - `validation.rs`
    - 边界输入校验
  - `uniqueness.rs`
    - `(server_url, remote_disk_id)` 与 `(server_url, remote_backend_id)` 唯一键检查
  - `gateway_ops.rs`
    - connect / auth / open / describe 最小网络操作
  - `cleanup.rs`
    - session close、runtime invalidation、draft session cleanup
  - `event_reconciler.rs`
    - drain 事件并把 `NetworkClientState`、`DiskRuntimeStore`、`BackendRust` 收束一致
  - `draft_flow.rs`
    - draft 真状态写入、提交接管、dispose cleanup
- `src-tauri/src/browser_import_preview.rs`
  - browser import 协议解析、preview prepare、确认提交和 cleanup 编排
- `src-tauri/src/network/runtime_flow/`
  - `mod.rs`
    - network runtime 的挂载、拔出、删除最小编排
  - `rescan.rs`
    - 网络盘重扫四段执行流水与统一裁决
- `src-tauri/src/workflow/`
  - `network_runtime.rs`
    - network event 收束唯一闸口
  - `network_draft.rs`
    - draft command 的上层编排与跨 flow 串接
  - `runtime_disk.rs`
    - local/network runtime 的统一分派入口
- `src-tauri/src/commands/`
  - `browser_import_preview.rs`
    - browser import preview command 薄桥接
  - `network_disk.rs`
    - 网络盘 draft command 薄桥接
  - `disk.rs`
    - 磁盘 command 薄桥接
- `src-tauri/src/lib.rs`
  - 后台 watcher 定时调用 `workflow/network_runtime`

## `DiskRuntime` 与 `NetworkMedia`

网络盘 `DiskRuntime` 最小字段固定为：

- `local_disk_id`
- `disk_name`
- `server_url`
- `remote_disk_id`
- `auth_material`
- `capacity_bytes`
- `auto_mount`
- `configured_read_only`
- `source_read_only`

`DiskRuntime` 不负责：

- 持有 live `disksession`
- 持有 live connection
- 持有长期常驻 `NetworkMedia`
- 持有 `remote_backend_id`

`NetworkMedia` 只表示挂到 `BackendRust::Media` 的网络盘介质视图，固定显式持有：

- `remote_disk_id`
- `DiskSession`
- `SessionDescribe` 返回的 metadata

`DiskSession` 在这里仍只负责：

- `SessionDescribe`
- 对左侧公开 `ReadAt`
- 对左侧公开 `WriteAt`
- 在真正发单次共享数据面请求前统一吸收 `60KiB` 限制并拆片
- `Close`

它不负责：

- `ConnHeartbeat`
- connection 保活

### 共享 `network_core` 的连接层发送口径

`tauri-client` 后端当前直接复用共享 `network_core` 的 `GatewayConnection` 与 `DiskSession`，因此所有 draft、重扫、挂载和运行态 I/O 都继承同一条连接层发送语义：

- connection writer 固定为 `heartbeat queue + urgent queue + normal queue`
- 当前 frame 一旦开始发送就不打断；下一帧固定按 `heartbeat -> urgent -> normal` 选择
- `ConnHeartbeat` request/response 固定进入 `heartbeat queue`
- `AuthStart`、`AuthFinish`、`SessionOpen`、`SessionDescribe` 的 request/response，以及 `SessionCloseNotice`，固定进入 `urgent queue`
- `ReadAt`、`WriteAt`、`SessionDataChangedNotice` 固定走普通发送序列
- `DiskSession::close()` 会先进入本地 `closing`，随后新的同 session `ReadAt / WriteAt` 会直接本地失败
- 这一版还不会按 session 主动清扫已经进入 connection 普通队列的旧业务帧

业务连接阶段由共享 `network_core` 的单个 `yumedisk-network-io` owner 独占 socket 与 TLS 状态。TCP 固定清除 read/write timeout 并切换为非阻塞模式，由 `mio` readiness 同时推进读写；发送入队通过 `Waker` 唤醒 owner，不允许先清空普通发送队列再读 socket。`zydns` 在该阶段使用显式 TLS I/O pump，分别推进密文读取、record 处理、明文 frame 解码、明文写入和密文排空，不通过 TLS stream 包装隐藏阻塞等待。TCP connect、TLS 握手和 Hello 仍是各自带显式 `5s` 超时的 bootstrap。

`NetworkMedia` 不负责：

- 建连
- 认证
- 自动重连
- 重扫
- 共享数据面单次 `60KiB` 协议拆片

### I/O 与 cache 边界

当前 `tauri-client` 的 I/O 固定口径为：

- `NetworkMedia` 继续先按真实 `disk_size_bytes` 做越界判断
- `ro` 旁路和 `rw` cache 右侧都直接调用 `DiskSession::read_at()` / `write_at()`
- `DiskSession` 左侧吸收任意长度读写请求
- `DiskSession` 在真正发单次共享数据面请求前统一按 `60KiB` 拆成多个子请求
- server 不负责替 client 做跨请求重组

当前 `tauri-client` 的 `rw` 缓存路径固定口径为：

- `mux` 先按 `SessionDescribe.disk_size_bytes` 对外层请求做真实越界判断
- `cache` 右侧 `DiskSessionAtIo` 会把真实容量按 cache block size 视为一个向上对齐后的逻辑尾块，只用于服务最后一个不足整块的块
- 命中最后一个不足整块的尾块时，读路径只拉取真实前缀并在本地补 `0`；写路径只推送真实前缀，超出真实 EOF 的尾部直接丢弃
- `rw` 路径的 `write_locked()` 成功，只表示本地 cache 已接受写入，不再等价于远端已经确认写成功
- 若后续 flush 失败，包括最后短尾块的真实前缀写失败，当前项目不把这个延迟失败再追到 kernel，也不额外提供解释或恢复语义

### 当前前端代码落点

创建网络盘 feature 当前已收成：

- `src/features/createNetworkDisk/CreateNetworkDiskDialog.vue`
  - 对话框壳与组合
- `src/features/createNetworkDisk/useNetworkDraftFlow.ts`
  - 本地交互态与 invoke 编排
- `src/features/createNetworkDisk/NetworkDraftForm.vue`
  - 服务器地址、磁盘名、领盘码输入区
- `src/features/createNetworkDisk/NetworkDraftList.vue`
  - draft 列表区
- `src/features/createNetworkDisk/networkDraftError.ts`
  - 错误码到中文文案映射

固定口径仍然是：

- 后端 draft 才是真状态
- 前端只持有当前对话框交互态
- 前端不复制一套独立网络运行态

## 浏览器导入确认主链

### 展示闸口

browser import preview 当前固定只在以下条件同时满足后才允许对前端可见：

- 主窗口 ready
- `app session` ready

固定结果：

- 冷启动期间即使已经收到 URI 并完成 `entry` 拉取，也只会先进入宿主 preview 队列
- 只有前端页面稳定、主窗口显示且 `app session` 已打开后，才会正式把当前顶层 preview 放出来

### `entry` 入队

当前 `tauri-client` 只从 `entry` 解析：

- `display_name`
- `server_url`
- `claim_code`

这些字段先写入 `BrowserImportPreviewState`，初始 phase 固定为 `pending`。

当前明确不做：

- 不保存 `consume_url`
- 不保存 `entry_url`
- 不保存 `source_uri`
- 不直接创建 draft
- 不直接创建正式 `DiskRuntime`

### 顶层放出与准备

当前 preview 队列固定语义为：

- 新 URI 到达时先按激活顺序入队
- 若当前已经有可见顶层 preview，则新项只隐藏排队
- 只有当没有可见顶层时，下一项才允许露出
- 露出后的顶层若仍是 `pending`，才启动自己的 prepare 链

prepare 固定流程：

```text
parse and normalize server_url
  -> acquire/reuse GatewayConnection by normalized server_url
  -> authenticate(claim_code)
  -> SessionOpen(auth_id)
  -> build DiskSession
  -> SessionDescribe(session_id)
  -> store prepared(remote_disk_id, session, metadata)
```

固定结果：

- prepare 成功后，顶层 preview 进入 `ready`
- prepare 失败后，顶层 preview 进入 `failed`
- `capacity_bytes` 和 `read_only` 只在 `ready` 后对前端可见
- 顶层未关闭前，后续隐藏项不允许抢先开始第二条 prepare

### 前端展示口径

当前顶层 preview 对话框固定展示：

- 显示名称
- 服务器地址
- 领盘码
- 容量
- 是否只读

固定交互语义：

- `X` 与 `取消` 语义相同，只关闭当前顶层
- `确认` 只在 `ready` 时可点
- `preparing` 时，容量和是否只读显示 `获取中...`
- `failed` 时保留对话框并显示简短错误

当前前端事件口径固定为：

- `browser-import-preview-stack-changed` 是 preview 栈的权威真源
- 命令返回值不再反向覆盖更新后的事件快照

### 确认

当前 browser import 的确认链固定独立于 draft：

```text
select current top prepared preview
  -> duplicate check by (server_url, remote_disk_id) and (server_url, remote_backend_id)
  -> write formal DiskRuntime
  -> persist client state
  -> insert opened_session
  -> remove current top preview
  -> reveal next hidden preview if any
```

固定要求：

- browser import 不复用创建网络盘对话框的 draft UI
- 确认成功后直接生成正式网络盘卡片
- 新卡片直接收为 `unmounted`
- 不在确认链里同步执行全局 `rescan_network_runtimes(...)`
- 后续首页刷新通过 `network-runtime-changed` 事件驱动

### 关闭与 cleanup

当前顶层关闭后固定按 phase 执行 cleanup：

- `preparing`
  - 不立即关闭 session
  - 等异步 prepare 线程自己收尾
- `ready`
  - 关闭该 preview 持有的临时 `disksession`
  - 再按 `server_url` 做 `cleanup_connection_if_idle`
- `pending` / `failed`
  - 不存在可接管 session
  - 直接按 `server_url` 做 `cleanup_connection_if_idle`

固定结果：

- 取消或关闭不会写入正式配置
- 已确认成功的 preview 不再走这条 cleanup，而是由正式 `opened_sessions` 接管后续生命周期

## 创建网络盘对话框主链

### 测试连接

固定流程：

```text
parse and normalize server_url
  -> find connection by normalized server_url
  -> reuse if exists
  -> else (optional TLS) -> Hello -> transport
```

当前 UI 规则：

- 服务器地址输入框只接收 `zydn://host:port` 或 `zydns://host:port`
- TLS 由 scheme 唯一决定，不再展示独立 TLS 开关
- 当前 draft 建立后若修改 URL，旧 draft 会先完成 cleanup，再按新 URL 建连

### 添加临时网盘

固定流程：

```text
authenticate(claim_code)
  -> SessionOpen(auth_id)
  -> SessionDescribe(session_id)
  -> duplicate check by (server_url, remote_disk_id) and (server_url, remote_backend_id)
  -> write draft item
```

若命中重复：

- 当前添加直接失败
- 关闭这次新打开出来的 `disksession`
- 不写入 draft
- 不额外显式做 connection cleanup

### 删除临时卡片

固定流程：

- 关闭该 draft 项对应的 `disksession`
- 从 draft 列表移除该项

当前明确不做：

- 删除临时卡片时立即做 connection cleanup

draft 产生的 connection cleanup 统一延后到对话框消失时处理。

### 提交

固定流程：

1. 把保留的 draft 项写成正式 `DiskRuntime`
2. 先持久化 `DiskRuntime`
3. 再把 draft 持有的 live `disksession` 接管进 `opened_sessions`
5. 不自动创建 `NetworkMedia`
6. 最后立即执行一次网络盘重扫

当前实现结果是：

- 提交成功后，网络盘会在同一条工作流里被重扫收束
- 若接管过来的 live `disksession` 可复用，则对应 `DiskRuntime` 会转成 `unmounted`
- 若后续重扫失败，则对应 `DiskRuntime` 仍会落回 `invalid`

提交前要再次执行防御性重复检查，不能只依赖“添加时检查一次”。

### 对话框消失

当前额外增加一个统一 cleanup 闸口：

- 创建网络盘对话框消失时

它覆盖：

- 点击取消
- 点击提交
- 点击右上角关闭

固定口径：

- 取消或直接关闭时，关闭 draft 持有的全部临时 `disksession`
- 提交时，保留已被正式接管的 live `disksession`
- 最后统一做一次 draft 级 connection cleanup sweep

## 重扫、挂载、拔出、删除

### 重扫

网络盘重扫当前已经收成四段执行流水：

1. 收集全部网络盘任务
2. 按 `server_url` 汇总分组
3. 为每个盘获取 fresh candidate
4. 统一裁决并统一提交

第三段固定流程是：

- 优先复用当前 live `opened_session`
- live `opened_session` 不可用时，解析已持久化的 `server_url`，再做 `connect -> auth -> open -> describe`
- 当前轮次只暂存 candidate，不立即写回 `runtime_store`

第四段固定流程是：

- 以本轮 fresh `SessionDescribe.metadata.backend_id` 为唯一 backend 真源
- 按 `(server_url, remote_backend_id)` 做 authoritative 冲突裁决
- 统一清理 stale session / loser session
- 最后一次性更新 `DiskRuntime`、`opened_sessions` 和 connection cleanup

当前冲突矩阵固定为：

- 同 `(server_url, remote_backend_id)` 若只有一个 candidate，则直接保留
- 若有多个 candidate 且存在一个或多个 `ro`，只保留一个 `ro`
- 保留者固定为 `local_disk_id` 数值最小的那个 `ro`
- 其余 `rw/ro` 一律置为 `invalid(网络盘后端冲突)`
- 若该组没有任何 `ro`，则整组全部 `invalid(网络盘后端冲突)`

mounted runtime 在重扫中的当前实现还有一条额外约束：

- 只有复用原 live `opened_session` 时，才允许保持 mounted
- 只要本轮拿到的是 fresh reopened session，即使原来是 mounted，也必须回到 `unmounted`
- 这样可以避免挂载侧 `NetworkMedia` 继续绑定旧 session

### 挂载

固定流程：

```text
find DiskRuntime by local_disk_id
  -> find live disksession by (server_url, remote_disk_id)
  -> build NetworkMedia(disksession + metadata)
  -> create managed disk
```

若找不到 live `disksession`，该盘直接视为 `invalid`。

### 拔出

当前最小闭环固定为：

- 从 `BackendRust` 移除 managed disk
- 状态回到 `unmounted`
- 不关闭 live `disksession`
- 不主动回收 connection

### 删除

当前最小闭环固定为：

1. 若当前已挂载，先 eject
2. 若存在 live `disksession`，则关闭该 `disksession`
3. 删除对应 `DiskRuntime` 与持久化记录

固定要求：

- 删除后清理 live `disksession`
- 删除逻辑不额外显式调用 connection cleanup
- connection 是否释放只交给 session-close 路径自动判定

## 编辑边界

网络盘编辑当前只允许修改：

- `disk_name`
- `auto_mount`

当前不允许通过编辑修改：

- `server_url`
- `remote_disk_id`
- `auth_material`

如果要改变这些字段，固定走“删除旧盘，再重新添加新盘”。

`remote_backend_id` 不在这里的原因是：

- 它当前不是可编辑字段
- 它不是持久化配置字段
- 它只属于当前 live/staged `SessionDescribe` 真状态

## 文件盘路径判重边界

文件盘完整路径判重当前已经正式落地，但它只属于本地文件盘。

固定规则：

- 判重键为完整文件路径
- 归一化口径为：
  - 转绝对路径
  - 折叠 `.` / `..`
  - Windows 下按大小写不敏感比较
- `create_file_disk(...)` 按完整路径拒绝重复
- `create_new_file_disk(...)` 按完整路径拒绝重复
- 配置恢复遇到重复路径时，保留第一条，其余标为 `invalid(文件路径重复)`
- 本地文件盘重扫不会把这些重复项重新洗回可用状态

这条规则当前明确不进入：

- `network/`
- `remote_backend_id`
- 网络盘重扫裁决

## 故障与 cleanup

### 断线分类

`network-core` 先在连接和逻辑 session 的唯一边界完成故障分类，Tauri 只消费分类后的事件：

- TCP/TLS 断开、连接建立失败、心跳超时和 `Transport`/`SessionUnavailable` 属于可恢复通信故障
- 可恢复通信故障进入 `GatewayRuntime` 的自动重连流程，保留逻辑 `DiskSession`、已挂载的 Backend target 和 `NetworkMedia`
- 协议帧损坏、不可恢复的协议状态、认证失败、元数据不一致和非网关关闭类的明确 session close 属于终态故障
- 终态故障只收束对应逻辑盘，清理其 target、media 和 live session，最终将该盘置为 `invalid`
- 用户拔出、删除和应用退出属于主动关闭流程，不得被自动重连复活

### 当前实现

当前 `tauri-client` 的具体策略是：

- 收到 `SessionDataChangedNotice` 时：
  - 若目标 session 当前已挂载，则调用本地 data-changed 通知入口
  - 若目标 session 仅处于已打开未挂载状态，则当前最小闭环直接忽略
  - 同一轮重复 notice 会先去重，再下沉一次本地通知
- 网关发送 `SessionCloseNotice(GATEWAY_SHUTDOWN)` 时，逻辑 session 请求 runtime 重连；已挂载盘仍保持 `mounted`，未挂载 live session 仍保持 `unmounted`
- 可恢复 connection lost 事件只清理没有自动重连能力或已经进入终态的 session；自动重连 session 保留在 `NetworkClientState`
- `NetworkMedia` 读写遇到 `SessionUnavailable` 等临时错误时，等待 `DiskSession` 的 availability gate；只有确认 session 已进入 terminal 才上报失效事件
- `NetworkMedia` 的 cache flush、后台回写和直通读写都复用同一个 `DiskSession`，不保存旧物理 connection
- 重连 worker 在新物理 connection 上重新执行 `AuthStart -> AuthFinish -> SessionOpen -> SessionDescribe`，校验稳定 metadata 后原子替换 binding 并唤醒等待 I/O
- `backend_id` 只作为当前 `SessionDescribe` 的运行时 backend 身份；服务端重启后的变化本身不触发 invalid
- 终态事件由唯一 event reconciler 收束：若当前已挂载则先移除 target 并释放 media，再清理对应 live `disksession`，最后将 runtime 置为 `invalid`
- 不再把 rescan 作为正常断线恢复入口；rescan 只负责显式扫描和启动恢复时的候选裁决

### connection cleanup 触发点

当前 `tauri-client` 的 cleanup 仍只有明确的生命周期闸口：

1. `disksession` 关闭路径
2. 创建网络盘对话框消失路径
3. 终态事件收束路径
4. 应用退出路径

当前明确不做：

- 任意时刻只要 connection 暂时空闲就立即关闭
- 独立后台 idle sweeper
- 删除临时卡片时立即回收 connection
- 可恢复断线期间主动清理 connection 或把网络盘重置为 invalid

## 当前最小闭环结论

当前 `tauri-client` 网络盘目标模型固定为：

- 一个 `NetworkClientState` 管多个 `server_url` connection
- 一个 connection 可以并存多个已打开 `disksession`
- 已打开 `disksession` 可以被重扫复用
- `remote_backend_id` 只属于当前 live/staged `SessionDescribe` 真状态，不持久化
- 挂载时才创建 `NetworkMedia`
- 网络重扫已经固定为四段执行流水
- 同 `(server_url, remote_backend_id)` 冲突时只保留一个 `ro`
- 拔出后保留 live `disksession`
- 删除后关闭 live `disksession`
- `SessionDataChangedNotice` 只驱动本地 data-changed 通知，不驱动 invalidation
- 文件盘完整路径判重是独立本地规则，不混入网络盘逻辑
- 可恢复通信故障保留逻辑盘、target 和 media，由 `GatewayRuntime` 自动重建物理连接并恢复 session
- 终态协议/认证/元数据故障只使对应逻辑盘转为 `invalid`
- 重连期间卡片主状态维持三态，并由 `reconnecting` badge 表示临时恢复状态
- 重连恢复统一由 `network-core` 的 runtime/session 流程完成，不依赖后续 rescan
