# rust-cli Client

## 定位

本文档只描述当前 `rust-cli` 的实现约定。

它承接 `docs/protocols/network` 没有定义的 client 侧策略，包括：

- connection 复用范围
- auth/open lane 的本地对象组织
- `NetworkMedia` 如何绑定 metadata
- `remote_backend_id` 如何参与本地重复拒绝
- `SessionDataChangedNotice` 的宿主处理方式
- session / connection 故障后的当前清理策略
- session 关闭后何时回收 connection

## 当前对象结构

当前 `rust-cli` 侧主结构固定为：

```text
CliHost
  -> NetworkMountRegistry
    -> NetworkRuntime
      -> endpoint[server_url]
        -> GatewayRuntime
        -> ReconnectCoordinator
        -> generation/binding matrix
      -> logical session[logical_session_id]
    -> MountedNetworkDisk[*]
      -> DiskSession
      -> NetworkMedia
```

关键对象职责如下：

### `GatewayConnection`

表示一条可复用的 `client-gateway` 业务连接，负责：

- 持有规范化 `ServerUrl`，并从中唯一派生 TCP endpoint、TLS 模式和 endpoint identity
- client `Hello`
- framed transport 收发
- `request_id` 分配与请求配对
- `ConnHeartbeat`
- auth/open in-flight lane 互斥
- connection 内 `auth_id` 与 `session_id` 生命周期追踪
- `SessionDataChangedNotice` / `SessionCloseNotice` / disconnect 事件上报

它不负责：

- 盘对象元数据缓存
- 自动重试认证
- 自动重新打开 session

### `GatewayConnection` 当前发送优先级约定

当前 `rust-cli` 通过共享 `network_core` 的 `GatewayConnection` 持有 connection 级三级发送队列与单一 physical writer：

- 一条 `heartbeat queue`
- 一条 `urgent queue`
- 一条 `normal queue`
- 当前 payload 一旦开始发送就不打断；下一帧固定按 `heartbeat -> urgent -> normal` 选择
- 选出的完整 payload 交给 `transport_client` 的 I/O owner，由 `frame` 写长度和 payload；`transport_client` 不判断 session、pause 或压缩版本

当前进入 `heartbeat` 的 client-gateway 控制帧固定为：

- `ConnHeartbeat` request/response

当前进入 `urgent` 的 client-gateway 控制帧固定为：

- `AuthStart` request/response
- `AuthFinish` request/response
- `SessionOpen` request/response
- `SessionDescribe` request/response
- `SessionPause` request/response
- `SessionResume` request/response
- `CompactRenegotiate` request/response
- `SessionCloseNotice`

当前不进入 `heartbeat / urgent`：

- `ReadAt`
- `WriteAt`
- `SessionDataChangedNotice`

业务连接阶段的 TCP socket 固定清除 read/write timeout 并切换为非阻塞模式。单个 `yumedisk-network-io` owner 独占 socket 与 TLS 状态，通过 `mio` readiness 同时推进可读和可写方向；任一发送队列入队后只通过 `Waker` 唤醒该 owner，不存在“先清空普通发送队列，再尝试读取 socket”的阶段顺序。

`zydns` 的业务热路径不再通过 `StreamOwned::read/write` 隐式等待 socket。I/O owner 在可读事件中显式执行 TLS 密文读取、record 处理和明文 frame 解码，在可写事件中显式执行 frame 明文写入和 TLS 密文排空。只有当前 frame 的对应密文全部送入 socket 后，writer 才能选择下一帧；TCP connect、TLS 握手和 Hello 仍属于有界 bootstrap，各自保留显式 `5s` 超时。

### `AuthGrant`

表示一次成功认证后的显式授权：

- `disk_id`
- `auth_id`

它只是 `SessionOpen` 的输入，不等于已打开会话。

### `DiskSession`

表示逻辑网络盘 session。它的当前物理 binding 不是逻辑身份的一部分：

- `logical_session_id` 在整个逻辑盘生命周期内保持不变
- 当前 binding 携带 `connection generation` 和本轮 `wire session_id`
- 可恢复 session 的认证材料、metadata 一致性预期和等待中的 I/O 由独立的
  `ReconnectCoordinator`/session 对象持有

它负责：

- 对左侧公开 `ReadAt`
- 对左侧公开 `WriteAt`
- 在真正发单次共享数据面请求前统一吸收 `60KiB` 限制并拆片
- `Close`

它不负责：

- `ConnHeartbeat`
- connection 保活
- endpoint 连接复用
- 自己创建 socket 或第二个重连 worker

补充说明：

- `DiskSession::close()` 会先把本地状态切到 `closing`，再发送 `SessionCloseNotice`
- 一旦 session 进入 `closing`，新的同 session `ReadAt / WriteAt` 会直接本地失败
- 物理连接断开时仅清理当前 binding；自动重连 session 进入等待，连接恢复后重新执行
  `AuthStart -> AuthFinish -> SessionOpen -> CompactRenegotiate -> SessionResume -> SessionDescribe`，校验 metadata 一致后原子发布新 binding
- 尚未发出的 I/O 可以在新 binding 上继续；已经发出但未收到回应的写请求不做无条件重复提交

### `MountedNetworkDisk`

表示 `NetworkMountRegistry` 中一条已经成功挂到 backend 的网络盘记录，当前承接：

- `server_url`
- `disk_id`
- `remote_backend_id`
- `DiskSession`
- `disk_size_bytes`
- `read_only`
- `cache_enabled`

它负责：

- 作为本地已挂载网络盘的注册项
- 向宿主导出挂载结果和 debug 视图
- 参与 `(server_url, remote_disk_id)` / `(server_url, remote_backend_id)` 重复拒绝
- 在清理阶段保留足够的 session / server URL 信息

它不负责：

- 实际读写
- 协议认证
- cache 内部行为

### `NetworkMedia`

实现在 `windows/host-media/src/network_media.rs`，由 `rust-cli` 与 `tauri-client` 共用。它表示真正挂到 backend 的网络盘介质视图，固定显式持有：

- `disk_id`
- `disk_size_bytes`
- `read_only`
- `cache_enabled`
- invalidation handler 分发器
- 一个实际数据路径
  - 直通 `Direct`
  - 或 `CachedRw`

`NetworkMedia` 不负责：

- 认证
- 建连
- connection heartbeat
- 自动重连
- 自动 reopen
- 共享数据面单次 `60KiB` 协议拆片
- `remote_backend_id` 重复拒绝

当前 `remote_backend_id` 不保存在 `NetworkMedia`，而是保存在 `MountedNetworkDisk`，只用于本地重复拒绝与挂载注册管理。

## NetworkRuntime 与矩阵职责

`NetworkRuntime` 是 rust-cli 网络盘的唯一 endpoint/session 入口，负责：

- 按规范化 `EndpointKey` 复用物理连接；同一 endpoint 同时只允许一个连接推进者；
- 分配单调递增的 `ConnectionGeneration`，并把旧 generation 的事件隔离在矩阵范围之外；
- 注册 `LogicalSessionId`，维护 endpoint 与 logical session 的映射；
- 在同一物理连接的 control lane 中完成初始 `AuthStart/AuthFinish -> SessionOpen -> CompactRenegotiate -> SessionResume -> SessionDescribe`；
- 为自动重连 session 创建一个 endpoint 级 `ReconnectCoordinator`，恢复时重新认证、开盘、描述并原子替换 binding；
- 向宿主提供 endpoint/session 快照，宿主不再复制一份连接池或 generation 状态。

`GatewayRuntime` 只承载当前物理 connection、generation、控制 lane 和物理生命周期事件。逻辑 session 的注册表、恢复 worker、binding 等待和 terminal 结束由 `ReconnectCoordinator` 持有；`CliHost` 只负责 stdio 命令、`BackendRust` target 与 `NetworkMedia` 的宿主绑定。

因此同一 endpoint 上可以同时存在多个逻辑盘，即使它们的 reconnect 策略不同，也不会用一个盘的生命周期覆盖其他盘。自动重连只清理和替换对应 logical session 的 binding；`backend_id` 变化本身不构成逻辑盘失效，只有 metadata 不一致或协议终态不匹配才结束对应 session。

## claim code 约定

当前 `rust-cli` 的 claim code 规则为：

- 总长度至少 `80`
- 全部字符必须是 `0-9a-zA-Z`
- 前 `16` 个字符作为 `disk_id`
- 整个 claim code 字节串计算 `SHA512`，得到 `auth_verifier`
- `algo_version = 1` 时，用该 `auth_verifier` 对 `AuthStart.salt` 做 `HMAC-SHA512`
- `auth_verifier` 和后续 `proof` 在线上传输都使用原始 `64` 字节，不做十六进制编码

这是一条 client 实现规则，不是 `docs/protocols/network` 强行规定的 UI 输入格式。

## runtime 命令面与缓存开关

当前 `rust-cli shell` 的相关命令面固定为：

- `auth <server_url> <claim_code> [target=<id>|<id>] [cache=<true|false>] [reconnect=<true|false>]`
- `cc [fifo=<n>] [lru=<n>] [temps=<n>] [tempio=<n>] [pre=<n>] [block=<bytes>] [scan=<ms>] [ttl=<ms>]`
- `nc [compress=<true|false>]`

固定约定：

- `auth` 里的 `cache` 开关只作用于当前这一笔挂载
- `auth` 省略 `cache` 时，默认按 `true` 处理
- TLS 只由目标 `server_url` 的 scheme 决定：`zydn` 为明文，`zydns` 为 TLS before Hello
- network-core 使用 `rustls-native-certs` 加载系统 CA 池，并按 endpoint 主机名或 IP SAN 校验证书
- 连接池按规范化 `server_url` 隔离，`zydn` 与 `zydns` 不会静默复用同一连接
- `cc` 只修改“后续新建 network mount”使用的默认 cache 参数
- 已经建好的 `NetworkMedia` 不会因为后续执行 `cc` 而重新构建或热切换 cache
- 若当前挂载最终没有进入 cache 路径，则 `cc` 参数对该挂载不生效
- 当前默认 cache 参数固定为：
  - `fifo=1536`
  - `lru=768`
  - `temps=384`
  - `tempio=64`
  - `pre=768`
  - `ttl=3000`
  - `block=32768`
  - `temp_backend=memory`

因此当前 `rust-cli` 的 cache 控制分成两层：

- `auth cache=<true|false>` 决定“这一笔挂载要不要尝试接 cache”
- `cc ...` 决定“当这一笔挂载确实进入 cache 路径时，用什么默认 cache 参数”

## 连接复用范围

当前 `NetworkRuntime` 的 endpoint 键固定为规范化 gateway endpoint 地址字符串。

直接结果：

- 同一 gateway 地址上的不同盘认证与会话会优先复用同一条物理 `GatewayConnection`
- 同一 endpoint 只有一个连接推进者和一个 `ReconnectCoordinator`
- 不同 gateway 地址使用不同物理连接
- endpoint 的 physical generation 与逻辑 session/binding 通过 `NetworkRuntime` 矩阵接线
- 多条 connection 之间互不共享 `auth_id`、wire session 或 pending request

当前连接复用不按 `disk_id` 切分；`disk_id` 只参与逻辑盘唯一性判断。

## 当前挂载主链

`mount_network_disk` 当前固定执行：

```text
NetworkRuntime::open_session(NetworkSessionRequest)
  -> ensure/reuse endpoint and physical connection
  -> control lane: authenticate(claim_code)
  -> control lane: SessionOpen(auth_id)
  -> control lane: CompactRenegotiate(compact_versions)
  -> control lane: SessionResume
  -> control lane: SessionDescribe(session_id)
  -> create logical DiskSession + binding
  -> duplicate check by (server_url, remote_disk_id) and (server_url, remote_backend_id)
  -> resolve actual data path by (metadata.read_only, auth cache toggle)
  -> bind NetworkMedia(disk_id, session, metadata, cache_enabled, cache_defaults)
  -> create managed disk
```

固定约定：

- `SessionOpen` 成功后一定再做一次 `SessionDescribe`
- rust-cli 不从 `SessionOpen` 推导 metadata
- `remote_backend_id` 只从 `SessionDescribe` 获取
- `NetworkMedia` 一定显式记录 `disk_id`
- `auth cache=false` 不会阻止 `SessionOpen` / `CompactRenegotiate` / `SessionDescribe`，它只影响本地 `NetworkMedia` 选哪条数据路径
- 当前挂载结果里导出的 `cache_enabled` 是“实际启用状态”，不是单纯的命令输入值

## 压缩版本与重协商约定

挂载时 `DiskSession` 按当前 cache 和压缩档广告 compact 版本集：

- 压缩关：`{0}`
- 压缩开 + cache 关：`{0, 1, 2}`
- 压缩开 + cache 开：`{0, 1, 2, 3}`

`SessionOpen` 成功后 session 处于 Paused + 版本 `0`；打开流程随后发送 `CompactRenegotiate` 和 `SessionResume`，再执行 `SessionDescribe`。

交互 shell 执行 `nc compress=` 时，`CliHost` 遍历已挂载 session 调用 `DiskSession::renegotiate_compact`：

1. 停止新的数据请求进入，并设置该 session 的 writer gate；
2. 发送 `SessionPause`；
3. 把该 session 已排队但未发送的压缩帧改写为 raw；
4. 发送 `CompactRenegotiate`；
5. 发送 `SessionResume`；
6. 恢复数据请求和 writer gate。

重协商失败时客户端仍会尝试恢复 writer gate 和 `SessionResume`，并把错误返回给 shell。重协商成功后，新进入发送队列的请求使用新版本。

## 唯一性约定

当前 `rust-cli` 对同一 gateway 地址上的网络盘冲突规定如下：

- `(server_url, remote_disk_id)` 相同则拒绝
- `(server_url, remote_backend_id)` 相同则拒绝

直接结果：

- 不允许同时添加同一 backend 的 `rw` 和 `ro`
- 不允许同时添加同一 backend 的多个 `ro`
- `remote_backend_id` 只参与本地重复拒绝，不参与协议建连、认证或开会话

## 并发与 lane 规则

当前 `GatewayConnection` 本地生命周期状态固定有四块：

- `auth_in_flight`
- `open_in_flight`
- `auth_grants`
- `active_sessions`

本地执行规则与 `docs/protocols/network` 对齐：

- 同时最多一个 auth 过程
- 同时最多一个 `SessionOpen` 过程
- auth 与 open 互斥
- 已签发 `auth_id` 可以并存
- 已打开 session 可以并存
- 已打开 session 的读写可与后续 auth/open 并发

因此当前目标模型是：

- 一条 connection 可以挂多个盘 session
- 同一条 connection 上多盘读写可以并发
- 新 auth/open 不需要先关闭已经打开的其他 session

## I/O 与 metadata 实现

当前 `NetworkMedia` 在本地直接使用 `SessionDescribe` 返回的：

- `disk_size_bytes`
- `read_only`

同时当前本地还会在进入 `NetworkMedia` 之前单独使用：

- `backend_id`

I/O 的固定约定为：

- `NetworkMedia` 继续先按 `disk_size_bytes` 做越界判断
- 直通路径和 `cache` 右侧都直接调用 `DiskSession::read_at()` / `write_at()`
- `DiskSession` 左侧吸收任意长度读写请求
- `DiskSession` 在真正发单次共享数据面请求前统一按 `60KiB` 拆成多个子请求
- server 不负责替 client 做跨请求重组
- 共享数据面的单次 `60KiB raw 数据` 语义统一见 [data-plane](../../protocols/network/data-plane.md)

### 当前 `NetworkMedia` 路径选择固定约定

当前 `rust-cli` 的 `NetworkMedia` 路径选择固定为：

- `NetworkMedia` 先按 `SessionDescribe.disk_size_bytes` 对外层请求做越界判断
- 若 `SessionDescribe.read_only == true`，无论 `auth cache=<...>` 怎么传，都固定走直通 `Direct`
- 若 `SessionDescribe.read_only == false` 且 `auth cache=false`，固定走直通 `Direct`
- 若 `SessionDescribe.read_only == false` 且 `auth cache=true`，才进入 `CachedRw`
- `debug_network_mount` / `mounted ...` 输出中的 `cache_enabled` 表示这次挂载最终是否真的进入 `CachedRw`

### 当前 `CachedRw` 路径固定约定

当前 `rust-cli` 的 `CachedRw` 路径固定约定为：

- `cache` 只在 `metadata.read_only == false && auth cache=true` 时接入
- 接入 `cache` 时使用当次 bind 时刻的 `cc` 默认参数
- `cache` 右侧 `DiskSessionAtIo` 会把实际容量按 cache block size 视为一个向上对齐后的逻辑尾块，只用于服务最后一个不足整块的块
- 命中最后一个不足整块的尾块时，读路径只拉取实际前缀并在本地补 `0`；写路径只推送实际前缀，超出实际 EOF 的尾部直接丢弃
- `rw` 路径的 `write_locked()` 成功，只表示本地 cache 已接受写入，不再等价于远端已经确认写成功
- 若后续 flush 失败，包括最后短尾块的实际前缀写失败，当前项目不把这个延迟失败再追到 kernel，也不额外提供解释或恢复语义

## 当前故障处理策略

`docs/protocols/network` 只定义 session / connection / route 失效事实。当前 `rust-cli` 采用的具体策略是：

- session 被主动关闭时：直接卸载并清理该盘
- 收到 `SessionCloseNotice(RouteLost)` 时：`reconnect=true` 只暂停对应 logical session，并在当前物理连接上重新执行 auth/open/renegotiate/resume/describe；同 endpoint 其他盘不受影响
- 收到 `SessionCloseNotice(GatewayShutdown)` 时：进入 endpoint 级自动重连
- 收到其他终态 `SessionCloseNotice`，或 `reconnect=false` 收到 RouteLost 时：只终止并清理对应盘
- RouteLost 恢复时，`AuthStart` 与 `AuthFinish` 返回的 `ErrAuthFailed` 都映射为可重试 `UnauthorizedDisk`；storer 恢复后继续在同一在线 connection 上完成 session binding
- connection 断开或 `ConnHeartbeat` 超时时：
  - `reconnect=false` 的 session 沿用失效/清理策略
  - `reconnect=true` 的 session 保留挂载对象，清理旧 binding，进入等待并由 coordinator 自动恢复
- `NetworkMedia` 读写遇到终态错误时：触发 invalidation handler，标记该盘等待清理，然后卸载

当前不引入：

- 跨物理 generation 复制旧 `auth_id`、wire `session_id` 或 pending request
- 对未确认的写请求无条件重复提交

补充说明：

- 当前 `GatewayConnection` 仍负责 `ConnHeartbeat`
- `ConnHeartbeat` 当前按固定 `5s` 周期发送
- 单次 heartbeat response timeout 当前为 `5s`
- TCP connect、TLS 握手与 `Hello` 当前各自收为显式 `5s` 超时

## 诊断观测范围

共享 `network_core` 只提供与具体记录器无关的只读数字快照，不依赖 YDDR，也不负责创建 incident 或写日志。当前观测面固定包括：

- `GatewayConnection`：连接状态、pending request 数、最老请求的 operation/session/offset/length 和等待时间、auth/open lane、活动 session/auth grant、notice/response handler 在途量，以及 heartbeat request、最近响应和 deadline；
- transport：heartbeat/urgent/normal 队列深度与最老排队时间、当前不可中断 frame 的优先级/长度/已发送量/年龄、TLS 待发送密文、decoder 已缓存字节、入站待处理量、I/O owner 状态和最近读写进展；
- `DiskSession`：生命周期、终态错误种类、connection 是否存活，以及 session 是否仍在 connection 活动集合内。

所有快照都只做原子读取或有界 `try_lock`。锁竞争时对应 `available` 字段为 false，不等待业务锁；快照不包含服务器地址、disk ID、路径、payload、领盘码或 secret。诊断 handle 不改变 connection/session 所有权，也不能延长其生命周期。

`GatewayConnection` 在 transport 正在结束、尚未销毁时先调用 disconnect observer，并把 connection 与 transport 数字快照一并交给宿主。`rust-cli` 才负责把它映射成 YDDR transport incident 和 inline snapshot；remote session close、网络 I/O 终态错误、cache failure、AppKernel broken 与最终掉盘决策也由宿主映射。这样 `network_core`、cache 和 BackendRust 仍可被其他消费者直接复用，而 `rust-cli` 的产品语义集中在一个适配层中。

YDDR 的周期/事故 snapshot provider 只在 `NetworkMedia` 和挂载对象存活期间注册，registration 析构即注销。掉盘结束后 provider 消失属于正常的生命周期；transport 断开前的 inline snapshot 用来保留销毁前现场，session final snapshot 则只描述停止时仍然存活的对象。

## connection 清理触发点

connection 清理工作当前只发生在 session 关闭路径。

固定规则：

1. session 关闭或卸载时，先尝试 `Close(session_id)`
2. 然后调用 `release_connection_after_session_close`
3. 只有当该 connection 同时满足以下条件时，才关闭连接：
   - 没有活跃 session
   - 没有进行中的 auth 过程
   - 没有进行中的 `SessionOpen` 过程
   - 没有未消费 `auth_id`

也就是说：

- 不是只要 connection 暂时空闲就立即关闭
- 不是任意错误路径只要发现“当前没 session”就直接关
- 没有独立后台 idle sweeper
- 关闭判断入口固定在 session close / remove 路径

## `SessionOpen` 当前 client 约定

`docs/protocols/network` 不为 `SessionOpen` 失败定义统一业务语义。当前 `rust-cli` 的实现约定是：

- 只认 `OK + session_id` 为成功，成功响应体必须为空
- 打开成功后依次执行 `CompactRenegotiate` 和 `SessionResume`，再继续挂载流程
- 成功后始终再做 `SessionDescribe`
- 当前若收到项目自定义状态 `0x1202`，则映射为 `open-rejected`
- `open-rejected` 不会让 rust-cli 主动丢弃该 `auth_id`
- 该 `auth_id` 仍可在同一 connection 上继续等待后续重试或自然过期
- 其他 open 失败仍按 server 定义的 open failure 处理
- client 不从失败响应中推导 metadata
- client 不在协议层额外发明其他失败语义

若挂载流程在 open 之后、建盘之前失败，当前会：

- 尝试关闭刚打开的 session
- 再按 session close 路径决定是否释放 connection

## notice 与 disconnect 传播

当前 `NetworkMountRegistry` 的事件传播固定为：

- `SessionDataChangedNotice(session_id)` 只作用于匹配 `(server_url, session_id)` 的挂载
- 若目标 session 当前已挂载到本地 managed disk，则调用本地 data-changed 通知入口
- 若目标 session 当前仅处于已打开未挂载状态，则当前最小实现直接忽略
- `SessionCloseNotice(session_id)` 先由 `NetworkRuntime` 按 reason 和 binding generation 分流；RouteLost 的 Auto session 保持挂载并恢复 binding，终态才通知宿主清理匹配 logical session
- disconnect 由 `NetworkRuntime` 将匹配 endpoint 的 Auto session 转入等待；宿主不直接按 `server_url` 批量卸载
- 实际卸载动作在 `reap_dead_network_disks` / remove 流程中完成

这保证了：

- `SessionDataChangedNotice` 只表达数据变化，不触发 invalidation
- `SessionCloseNotice` / disconnect 的可恢复分支只更新矩阵和唤醒 coordinator，终态分支才标记失效
- 真正的 backend 卸载仍走宿主自己的删除路径
