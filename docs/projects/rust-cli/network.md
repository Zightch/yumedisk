# rust-cli Client

## 定位

本文档只描述当前 `rust-cli` 的实现口径。

它承接 `docs/protocols/network` 没有定义的 client 侧策略，包括：

- connection 复用边界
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
    -> GatewayConnection[*]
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

### `GatewayConnection` 当前发送优先级口径

当前 `rust-cli` 通过共享 `network_core` 的 `GatewayConnection` 持有 connection 级双队列 writer：

- 一条 `urgent queue`
- 一条 `normal queue`
- 当前 frame 一旦开始发送就不打断；下一帧优先取 `urgent`

当前进入 `urgent` 的 client-gateway 控制帧固定为：

- `AuthStart` request/response
- `AuthFinish` request/response
- `SessionOpen` request/response
- `SessionDescribe` request/response
- `ConnHeartbeat` request/response
- `SessionCloseNotice`

当前明确不进入 `urgent`：

- `ReadAt`
- `WriteAt`
- `SessionDataChangedNotice`

### `AuthGrant`

表示一次成功认证后的显式授权：

- `disk_id`
- `auth_id`

它只是 `SessionOpen` 的输入，不等于已打开会话。

### `DiskSession`

表示一条已打开 session：

- 持有 `GatewayConnection`
- 持有 `session_id`

它负责：

- `SessionDescribe`
- 对左侧公开 `ReadAt`
- 对左侧公开 `WriteAt`
- 在真正发单次共享数据面请求前统一吸收 `60KiB` 限制并拆片
- `Close`

它不负责：

- `ConnHeartbeat`
- connection 保活

补充口径：

- `DiskSession::close()` 会先把本地状态切到 `closing`，再发送 `SessionCloseNotice`
- 一旦 session 进入 `closing`，新的同 session `ReadAt / WriteAt` 会直接本地失败
- 这一版还不会按 session 主动清扫已经进入 connection 普通队列的旧业务帧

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

表示真正挂到 backend 的网络盘介质视图，固定显式持有：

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

## claim code 口径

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

- `auth <server_url> <claim_code> [target=<id>|<id>] [cache=<true|false>]`
- `cc [fifo=<n>] [lru=<n>] [temps=<n>] [tempio=<n>] [pre=<n>] [block=<bytes>] [scan=<ms>] [ttl=<ms>]`
- `nc [compress=<true|false>]`

固定口径：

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

## 连接复用边界

当前连接池键固定为 gateway endpoint 地址字符串。

直接结果：

- 同一 gateway 地址上的不同盘认证与会话会优先复用同一条 `GatewayConnection`
- 不同 gateway 地址使用不同连接
- 多条 connection 之间互不共享 `auth_id`、session 或 pending request

当前连接复用不按 `disk_id` 切分。

## 当前挂载主链

`mount_network_disk` 当前固定执行：

```text
acquire/reuse GatewayConnection
  -> authenticate(claim_code)
  -> SessionOpen(auth_id)
  -> build DiskSession
  -> SessionDescribe(session_id)
  -> duplicate check by (server_url, remote_disk_id) and (server_url, remote_backend_id)
  -> resolve actual data path by (metadata.read_only, auth cache toggle)
  -> bind NetworkMedia(disk_id, session, metadata, cache_enabled, cache_defaults)
  -> create managed disk
```

固定口径：

- `SessionOpen` 成功后一定再做一次 `SessionDescribe`
- rust-cli 不从 `SessionOpen` 推导 metadata
- `remote_backend_id` 只从 `SessionDescribe` 获取
- `NetworkMedia` 一定显式记录 `disk_id`
- `auth cache=false` 不会阻止 `SessionOpen` / `SessionDescribe`，它只影响本地 `NetworkMedia` 选哪条数据路径
- 当前挂载结果里导出的 `cache_enabled` 是“实际启用状态”，不是单纯的命令输入值

## 唯一性口径

当前 `rust-cli` 对同一 gateway 地址上的网络盘冲突收口为：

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

## I/O 与 metadata 落地

当前 `NetworkMedia` 在本地直接使用 `SessionDescribe` 返回的：

- `disk_size_bytes`
- `read_only`

同时当前本地还会在进入 `NetworkMedia` 之前单独使用：

- `backend_id`

I/O 的固定口径为：

- `NetworkMedia` 继续先按真实 `disk_size_bytes` 做越界判断
- 直通路径和 `cache` 右侧都直接调用 `DiskSession::read_at()` / `write_at()`
- `DiskSession` 左侧吸收任意长度读写请求
- `DiskSession` 在真正发单次共享数据面请求前统一按 `60KiB` 拆成多个子请求
- server 不负责替 client 做跨请求重组
- 共享数据面的单次 `60KiB raw 数据` 语义统一见 [data-plane](../../protocols/network/data-plane.md)

### 当前 `NetworkMedia` mux 固定口径

当前 `rust-cli` 的 `NetworkMedia` `mux` 固定为：

- `mux` 先按 `SessionDescribe.disk_size_bytes` 对外层请求做真实越界判断
- 若 `SessionDescribe.read_only == true`，无论 `auth cache=<...>` 怎么传，都固定走直通 `Direct`
- 若 `SessionDescribe.read_only == false` 且 `auth cache=false`，固定走直通 `Direct`
- 若 `SessionDescribe.read_only == false` 且 `auth cache=true`，才进入 `CachedRw`
- `debug_network_mount` / `mounted ...` 输出中的 `cache_enabled` 表示这次挂载最终是否真的进入 `CachedRw`

### 当前 `CachedRw` 路径固定口径

当前 `rust-cli` 的 `CachedRw` 路径固定口径为：

- `cache` 只在 `metadata.read_only == false && auth cache=true` 时接入
- 接入 `cache` 时使用当次 bind 时刻的 `cc` 默认参数
- `cache` 右侧 `DiskSessionAtIo` 会把真实容量按 cache block size 视为一个向上对齐后的逻辑尾块，只用于服务最后一个不足整块的块
- 命中最后一个不足整块的尾块时，读路径只拉取真实前缀并在本地补 `0`；写路径只推送真实前缀，超出真实 EOF 的尾部直接丢弃
- `rw` 路径的 `write_locked()` 成功，只表示本地 cache 已接受写入，不再等价于远端已经确认写成功
- 若后续 flush 失败，包括最后短尾块的真实前缀写失败，当前项目不把这个延迟失败再追到 kernel，也不额外提供解释或恢复语义

## 当前故障收束策略

`docs/protocols/network` 只定义 session / connection / route 失效事实。当前 `rust-cli` 采用的具体策略是：

- session 被主动关闭时：直接卸载并清理该盘
- 收到 `SessionCloseNotice` 时：标记对应盘等待清理，然后卸载
- connection 断开或 `ConnHeartbeat` 超时时：标记该 connection 名下全部盘等待清理，然后卸载
- `NetworkMedia` 读写遇到终态错误时：触发 invalidation handler，标记该盘等待清理，然后卸载

当前不引入：

- 假死挂起态
- 自动重连
- 自动 reopen
- 失效后继续保留挂载对象

补充口径：

- 当前 `GatewayConnection` 仍负责 `ConnHeartbeat`
- `ConnHeartbeat` 当前按固定 `5s` 周期发送
- 单次 heartbeat response timeout 当前为 `5s`
- TCP connect、TLS 握手与 `Hello` 当前各自收为显式 `5s` 超时

## connection 清理触发点

connection 清理工作当前只发生在 session 关闭路径。

固定规则：

1. session 关闭或卸载时，先尝试 `Close(session_id)`
2. 然后调用 `release_connection_after_session_close`
3. 只有当该 connection 同时满足以下条件时，才关闭连接：
   - 没有活跃 session
   - 没有 auth 过程在飞
   - 没有 `SessionOpen` 过程在飞
   - 没有未消费 `auth_id`

也就是说：

- 不是只要 connection 暂时空闲就立即关闭
- 不是任意错误路径只要发现“当前没 session”就直接关
- 没有独立后台 idle sweeper
- 关闭判断入口固定在 session close / remove 路径

## `SessionOpen` 当前 client 口径

`docs/protocols/network` 不为 `SessionOpen` 失败定义统一业务语义。当前 `rust-cli` 的实现口径是：

- 只认 `OK + session_id` 为成功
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
- 若目标 session 当前仅处于已打开未挂载状态，则当前最小闭环直接忽略
- `SessionCloseNotice(session_id)` 只标记匹配 `(server_url, session_id)` 的挂载
- disconnect 只标记匹配 `server_url` 的全部挂载
- 真实卸载动作在 `reap_dead_network_disks` / remove 流程中完成

这保证了：

- `SessionDataChangedNotice` 只表达数据变化，不触发 invalidation
- `SessionCloseNotice` / disconnect 只负责标记失效
- 真正的 backend 卸载仍走宿主自己的删除路径

## 掉盘现场 network trace

为调查数据面长期负载下的掉盘问题，`network-core` 提供按连接创建的本地 trace。默认不启用；在客户端进程启动前设置：

```text
YUMEDISK_NETWORK_TRACE_DIR=<客户端本地目录>
```

trace 目录必须位于客户端本地磁盘，不能位于正在被测试的 YumeDisk。每条连接单独生成一个 `network-trace-*.log`，由独立后台线程批量写入。热路径只尝试把固定大小事件放入有界 ring；ring 满时业务不等待，并在 trace 快照中累计丢失数量。控制事件和数据事件使用不同 ring。

客户端 trace 至少记录以下时间点：

- `scsi_request` / `scsi_response`：两种 `NetworkMedia` 的 SCSI 入口及完成延迟
- `data_queue`：`ReadAt` / `WriteAt` 进入网络发送队列
- `data_response`：按 `request_id` 配对的网络响应延迟
- `control_queue` / `control_response`：控制帧入队及回应延迟
- `frame_send_begin` / `frame_send_end`：当前不可中断帧的实际物理发送区间
- `frame_received`：客户端收到完整协议帧的时间
- `drop_marker`：连接进入掉盘 debug 路径的时间

日志首行给出 wall-clock 锚点，事件行同时包含单调时间、`frame_id`、`operation_id`、`request_id`、`session_id`、opcode、offset、length、延迟和结果。原有 `drop-debug` 快照继续保留，并额外包含 trace ring 排队量、写入量和丢失计数。

在同一个目录启用 trace 时，`network-core` 还会创建一个 `network-diagnostic-*.log`。该文件由独立后台线程写入，记录 transport 的 `recv`/写帧错误返回、原始 OS 错误码、应用层返回阶段和用户态应用栈；掉盘路径会分配 `incident_id`，继续记录 gateway 的掉盘前快照、每个 pending 请求的年龄、transport close、pending 失败、lifecycle reset 和 disconnect handler 前后事件。诊断事件只记录元数据，不记录 payload、认证信息或领盘码；诊断 worker 的 flush 只发生在掉盘链收束后，不阻塞正常发送、接收和控制帧处理。
