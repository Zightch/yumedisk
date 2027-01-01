# rust-cli Client

## 定位

本文档只描述 `rust-cli` 宿主侧的挂载、唯一性、清理和 `host-media` 使用约定。

协议字段、连接复用、认证/开盘/描述、发送调度和压缩版本以 [`docs/protocols/network/`](../../protocols/network/README.md) 为准；compact 版本与接入语义见 [`compact 接入文档`](../compact/integration.md)。

- [transport](../../protocols/network/transport.md)
- [client-gateway](../../protocols/network/client-gateway.md)
- [auth-routing](../../protocols/network/auth-routing.md)
- [data-plane](../../protocols/network/data-plane.md)

## 当前对象结构

当前 `rust-cli` 侧主结构固定为：

```text
CliHost
  -> NetworkMountRegistry
    -> NetworkRuntime
      -> endpoint[ServerUrl]
      -> logical session[LogicalSessionId]
    -> MountedNetworkDisk[*]
      -> DiskSession（network-core 逻辑会话）
      -> Arc<CompactSession>（与注入编解码端口共用）
  -> BackendRust managed disk
    -> NetworkMedia（windows/host-media）
```

职责划分：

- `NetworkRuntime` 由共享 `network-core` 提供，负责 endpoint、物理连接代次、逻辑会话、端点租约和恢复；`CliHost` 不复制这些状态机。
- `MountedNetworkDisk` 是 `NetworkMountRegistry` 中一条已挂载记录，承接 `server_url`、`DiskSession`、同一份 `Arc<CompactSession>`、`cache_enabled` 和 `reconnect_enabled`；disk id、backend id、容量和只读属性从 `DiskSession::remote_disk_id()` 与 `DiskSession::metadata()` 实时读取，不保存副本。
- 一个逻辑会话只对应一个本地 devid，`LogicalSessionId` 取 devid 的数值。
- `NetworkMedia` 由 `windows/host-media` 提供，是应用持有的网络盘 `Media`（`ByteIo + DiskCallbacks`），持有 `DiskSession`、直通或缓存路径、系统弹出接管队列和 invalidation 分发器，不负责认证、建连、心跳或重连。编解码端口通过打开请求里的 `codec` 注入 `DiskSession`，`NetworkMedia` 不另持一份 compact 句柄。
- 每个网络盘挂载时创建自己的 `CompactSession`；压缩默认关闭。`compact devid=<id> <true|false>` 只修改指定已挂载网络盘的压缩开关，并按需刷新该会话的 compact 版本；不存在全局压缩开关。

## 当前挂载主链

`mount_network_disk` 当前固定执行：

```text
CompactSession::new(cache_enabled, false)（压缩默认关闭）
  -> NetworkSessionRequest {
       logical_session_id = device_id, server_url, credentials,
       reconnect = reconnect_enabled ? Auto : Disabled,
       codec: Arc::new(CompactCodec::new(Arc::clone(&compact)))
     }
  -> NetworkRuntime::open_session(request)
       -> register opening logical session; ensure/reuse endpoint and physical connection
       -> validate advertised_versions from injected codec
       -> connection open lane: AuthStart/AuthFinish
       -> SessionOpen(auth_id)
       -> CompactRenegotiate(advertised_versions)
       -> SessionResume
       -> SessionDescribe(session_id)
       -> publish logical DiskSession
  -> duplicate check by (server_url, remote_disk_id) and (server_url, remote_backend_id)
  -> resolve actual data path by (metadata.read_only, auth cache toggle, rocache)
  -> bind_with_cache_policy(session, false, cache_enabled,
       cache_defaults, rocache)
       -> with_invalidation_handler(cleanup_marker)
  -> wrap TracingMedia and create BackendRust managed disk
  -> insert MountedNetworkDisk(server_url, session, compact, media.cache_enabled(), reconnect_enabled)
```

固定约定：

- `SessionOpen` 成功后一定再做一次 `SessionDescribe`
- rust-cli 不从 `SessionOpen` 推导 metadata
- `remote_backend_id` 只从 `SessionDescribe` 获取
- `NetworkMedia` 一定显式记录 `disk_id`
- `auth cache=false` 不会阻止 `SessionOpen` / `CompactRenegotiate` / `SessionDescribe`，它只影响本地 `NetworkMedia` 选哪条数据路径
- 当前挂载结果里导出的 `cache_enabled` 是“实际启用状态”，不是单纯的命令输入值
- `auth` 挂载输出、`stats` 的 `network_mount` 行和宿主事件使用的 `session_id` 是逻辑会话身份；wire session ID 只随诊断快照的 `wire_session_id` 暴露，且只在一个物理连接代次内有效
- `NetworkRuntime::open_session` 失败由 `network-core` 自行撤销未发布会话；拿到 `DiskSession` 后，唯一性拒绝或后续挂载步骤失败时都调用 `DiskSession::close()` 收尾；端点只在没有逻辑会话（含打开中）、清理操作和租约时由 `network-core` 回收

认证材料格式、压缩版本广告集合和重协商时序由协议与 compact 文档定义，宿主只传当前 cache 档位；压缩由每个挂载自己的 `CompactSession` 控制，新挂载默认关闭。`network-core` 通过注入的 `CompactCodec` 读取广告版本和处理版本大于 0 的编解码，版本 0 的 raw/solid 由 `network-core` 本地处理，不直接依赖 compact 或 cache。

## 唯一性约定

当前 `rust-cli` 对同一 gateway 地址上的网络盘冲突规定如下：

- `(server_url, remote_disk_id)` 相同则拒绝
- `(server_url, remote_backend_id)` 相同则拒绝

直接结果：

- 不允许同时添加同一 backend 的 `rw` 和 `ro`
- 不允许同时添加同一 backend 的多个 `ro`
- `remote_backend_id` 只参与本地重复拒绝，不参与协议建连、认证或开会话

## runtime 命令面与缓存开关

当前 `rust-cli_generic` 的相关命令面固定为：

- `auth <server_url> <claim_code> [devid=<id>|<id>] [cache=<true|false>] [rocache=<true|false>] [reconnect=<true|false>]`
- `cc [fifo=<n>] [lru=<n>] [flushio=<n>] [block=<bytes>] [scan=<ms>] [ttl=<ms>] [flushlimit=<bytes>] [flushbatch=<bytes>] [readahead=<bytes>] [bigread=<bytes>] [bigwrite=<bytes>]`
- `compact devid=<id> <true|false>`
- `capture start [path=<file>]`
- `capture stop`
- `capture status`
- `stats`

`capture` 是顶层命令，只在当前 `rust-cli_generic` 进程内生效：

- `TracingMedia` 只包网络盘（实现 `ByteIo`），记录媒介 ByteIO `read_at` / `write_at` 收到的
  系统读写请求；cache 内部的 `LoadRemote`、flush 拼块和 flush 范围提交不在这里
  记录，需要用服务端 pcap 对比。
- `start` 不写 `path=` 时，默认写到系统临时目录的
  `yumedisk-diskcap-<unix-ns>.ydcap`。
- `capture start|stop|status` 的输出固定带 `error=...`：`-` 表示没有错误；
  非 `-` 表示采集写或收尾 flush 失败，此时输出的 `records` / `payload_bytes`
  不代表全部落盘。
- 已经存在活动采集时重复 `start` 返回 `capture-already-active`，不会截断当前活动
  文件，也不会碰另一个 `path=` 指向的文件。
- `.ydcap` 是二进制格式：24 字节头（`YDCAP1\0\0`、version、header size、
  record size、flags），每条记录 72 字节头加 payload；记录包含序号、墙钟
  起止时间、单调时钟、耗时、偏移、devid、操作、介质路径、状态、逻辑长度和
  数据内容。
- 服务端 pcap 与 `.ydcap` 用墙钟时间对齐；离线分析入口为
  `tools/analyze_yumedisk_io.py`，首轮结果见
  [cache-slow-link-direction-2026-11-25.md](../../validation/cache-slow-link-direction-2026-11-25.md)。

固定约定：

- `auth` 里的 `cache` 开关只作用于当前这一笔挂载
- `auth` 省略 `cache` 时，默认按 `true` 处理
- 每个网络盘挂载时压缩默认关闭；`compact devid=<id> <true|false>` 只作用于指定 devid 的已挂载网络盘：先更新该盘挂载时创建的同一 `CompactSession` 句柄的压缩开关，目标版本与当前 compact 版本不一致时调用 `refresh_compact`；刷新失败恢复原开关并返回错误。`compact` 不接受 `devid=all`，也不存在全局压缩开关；后续新挂载仍默认关闭压缩。
- `auth` 省略 `rocache` 时默认 `false`；只读盘继续走 Direct，不构建 cache
- `rocache=true` 仅在远端 `read_only == true` 时生效，通过
  `NetworkMedia::bind_with_cache_policy` 强制只读盘进入 `CachedRw` 读缓存；
  `write_at` 仍在入口按 `read_only` 拒绝，cache 不会接受写。这个开关仅用于
  `rust-cli` 开发者验证系统读写经过 cache 后会变成什么，不是产品只读缓存；
  `tauri-client` 不暴露，也不承诺跨盘或其他会话修改远端后本地缓存会失效，或系统
  重读一定拿到新值。产品默认只读盘仍走 `Direct`。
- 只读 `rocache` 的 `data-changed` 通知只转发给驱动，不做本地缓存失效
- TLS 只由目标 `server_url` 的 scheme 决定：`zydn` 为明文，`zydns` 为 TLS before Hello
- network-core 使用 `rustls-native-certs` 加载系统 CA 池，并按 endpoint 主机名或 IP SAN 校验证书
- 连接池按规范化 `server_url` 隔离，`zydn` 与 `zydns` 不会静默复用同一连接
- `cc` 只修改“后续新建 network mount”使用的默认 cache 参数；参数规范化复用 `host-media`/`cache` 的 `CacheConfig::normalized()`
- 已经建好的 `NetworkMedia` 不会因为后续执行 `cc` 而重新构建或热切换 cache
- 若当前挂载最终没有进入 cache 路径，则 `cc` 参数对该挂载不生效
- 默认 cache 参数不在本文重复，唯一默认参数表见
  [cache 运行约束](../cache/runtime-constraints.md#默认值)；`cc` 的字段语法见上文
  runtime 命令面。

因此当前 `rust-cli` 的 cache 控制分成两层：

- `auth cache=<true|false>` 决定“这一笔挂载要不要尝试接 cache”
- `cc ...` 决定“当这一笔挂载确实进入 cache 路径时，用什么默认 cache 参数”

## `NetworkMedia` 路径选择

当前 `rust-cli` 的 `NetworkMedia` 路径选择固定为：

- `NetworkMedia` 先按 `SessionDescribe.disk_size_bytes` 对外层请求做越界判断
- 若 `SessionDescribe.read_only == true`，默认固定走直通 `Direct`；只有显式
  `auth rocache=true` 时才通过 `bind_with_cache_policy` 进入只读 `CachedRw`
- 若 `SessionDescribe.read_only == false` 且 `auth cache=false`，固定走直通 `Direct`
- 若 `SessionDescribe.read_only == false` 且 `auth cache=true`，才进入 `CachedRw`
- `stats` 的 `network_mount` 行和 `auth` 挂载输出中的 `cache_enabled` 表示这次挂载最终是否真的进入 `CachedRw`

`CachedRw` 路径固定约定为：

- 默认只在 `metadata.read_only == false && auth cache=true` 时接入 `cache`；
  `auth rocache=true` 是只读盘仅供开发者验证的例外，不进入 `tauri-client`
- 接入 `cache` 时使用当次 bind 时刻的 `cc` 默认参数
- `cache` 右侧 `AlignedSession` 实现标准 `ByteIo`，接受任意 offset/length；实际容量按 cache block size 视为一个向上对齐后的逻辑尾块，仅用于块装载和短尾读写
- 命中最后一个不足整块的尾块时，读路径只拉取实际前缀并在本地补 `0`；写路径只推送实际前缀，超出实际 EOF 的尾部直接丢弃
- `rw` 路径的 `write_at()` 成功，只表示本地 cache 已接受写入，不再等价于远端已经确认写成功；`Cache::flush` 先排空本地脏块再调用下层 `flush`，网络会话 `flush` 返回 `UNSUPPORTED`
- 若后续 flush 失败，包括最后短尾块的实际前缀写失败，当前项目不把这个延迟失败再追到 kernel，也不额外提供解释或恢复语义

`NetworkMedia` 的 I/O 越界检查、单次共享数据面长度限制和拆片见 [data-plane](../../protocols/network/data-plane.md)；宿主只使用 `windows/host-media` 暴露的 `NetworkMedia` 接口。

## 运行时结构与事件推进

BackendRust 会话维护单一事件队列（`StopRequest`、`StopResult`、`DeviceRemoved`、`SessionBroken`）；会话打开时启动通知线程，每 50ms 轮询 AppKernel 的命令应答与会话通知，发现会话失效时投递 `SessionBroken`。上层通过 `next_event(timeout)` 取事件，事件入队唤醒等待者，取不到按超时返回。

`rust-cli` 和 `tauri-client` 共享的 `network-core` 运行时内部只有四个职责：

- **运行时**：持有端点表、逻辑会话登记表、关闭标志和事件出口，提供 `NetworkRuntime` 的打开会话、端点租约、数量查询和关闭全部入口；不复制连接与会话状态。
- **端点**：代表一个 server 地址，持有当前物理连接及其代次、活跃租约、这一轮建连推进者和按需恢复循环；同一端点一次只推进一轮建连。
- **连接**：代表一条物理连接代次，持有阻塞无关的传输/TLS、发送队列、心跳、认证授权、未完成请求和本代 wire session 到逻辑会话的对应关系；单一 I/O owner 使用 `mio` readiness 同时推进读写，分发线程只处理响应和通知，不在连接锁内执行回调。
- **逻辑会话**：持有身份、元数据、认证材料、注入的编解码端口、当前绑定、已选 compact 版本、状态、数据准入、初始打开与恢复共用的握手和唯一的关闭/终结流程。

固定规则：

- transport 业务阶段使用非阻塞 socket；发送入队通过 waker 唤醒 I/O owner，不先清空发送队列再读 socket。TLS 热路径推进 `read_tls`、TLS record 处理、明文 frame 解码和密文排空，不把 socket 等待隐藏在 TLS stream 包装内。
- 物理 writer 每次只持有一个 frame，按 heartbeat、urgent、normal 选择下一帧；当前 frame 的明文与对应 TLS 密文未全部送入 socket 前不切换。
- heartbeat、urgent、normal 三个发送队列都有界（默认上限 4、64、4096）。数据请求在队列满时等待容量，等待不设单笔超时；连接关闭、会话关闭或 owner 被淘汰会唤醒并失败。`SessionPause` 无超时；认证、会话打开、描述、`CompactRenegotiate` 和 `SessionResume` 的每笔控制请求各用 5 秒预算，覆盖排队和等待响应。
- 打开、数据读写、compact 刷新、断线恢复、关闭/终结和端点回收各只有一条流程；不存在矩阵投影、独立连接尝试表、独立网关运行时、恢复协调器或独立待打开会话表。
- 关闭整个运行时先停止全部会话，再硬断所有端点和在途连接尝试；单会话关闭/终结会停止数据面、唤醒等待者、在连接存活时发送关闭通知并清理 wire 会话，并让端点最后判断是否空闲回收。

`rust-cli` 的 `NetworkMountRegistry` 只在共享 `NetworkRuntime` 上安装一个事件处理器，按 `logical_session_id` 维护挂载与通知标记；宿主不按 endpoint 安装处理器，也不调用连接释放或注销入口：

- `SessionTerminal`：记录终态并按挂载表标记清理；
- `RemoteSessionClosed`：记录非正常关闭的远端原因；`RouteLost` / `GatewayShutdown` 且启用自动重连时不标记拔盘，由 `network-core` 恢复对应会话；固定会话或其他终态原因标记清理；
- `ConnectionDisconnected`：向 YDDR 记录连接断开诊断，并只为未启用自动重连的会话标记清理；
- `SessionDataChanged`：先按逻辑会话记录 devid，挂载登记完成后才投递。每次通知驱动前取走标记，失败时恢复；通知期间新到的标记留到下一轮。

远端开会话、Compact 协商和缓存配置读取不占用磁盘变更锁。建盘登记、通知驱动和拆盘按该锁串行。介质失效回调只标记所属的挂载实例，不按旧 devid 查找新盘。拆盘失败时保留登记和待处理事件；后端拆盘成功后才移除登记、关闭会话。

`rust-cli` 的 dead-network reaper 线程是唯一维护调度者，每 200ms 唤醒一次，依次排空 BackendRust 事件、转发网络 data-changed 和删除待清理的网络盘；每轮处理完当前积压，前台命令循环不重复执行这些动作。诊断 provider 只允许有界 `try_lock`、原子读取和数字转换，不为了保留诊断对象而延长 Backend、network session 或 cache 生命周期。诊断 sampler 与 incident worker 由显式通知响应 stop；生命周期 deadline 到期时保留 worker 供下一次 stop 重试，不做无界 `join`，也不允许未清理 worker 与下一代 session 并存。`rust-cli` 退出与 tauri 一致：退出时所有盘按 Discard 拆除，不等待 cache/flush，也不依赖网络会话；删盘、reaper 和退出都走冷拔入口。`rust-cli` 退出时先停止 YDDR，再销毁 `CliHost` 持有的 Backend、network 和 cache，使 final snapshot 在 provider registration 与业务对象仍存活时完成。

### 帧解码测试范围

`FrameDecoder::push`（`network-core/src/transport/tests.rs`）当前已有单元测试，覆盖下列边界：

| 边界 | 输入 | 预期 |
| --- | --- | --- |
| 半帧 | 一次 `push` 只给 2 字节长度头、4 字节长度头，或长度头齐全但 payload 不足 | 返回空帧列表，字节留在缓冲，不报错 |
| 粘帧 | 一次 `push` 含两个及以上整帧 | 按序返回全部 payload，缓冲推进到最后一帧之后 |
| 尾部残余 | 剩余 1 到 3 字节（测试覆盖 2、3 字节），不足以构成下一帧长度头 | 不消费、不报错，等下一次 `push` |
| 非法长度 | 长度字段换算出的 payload 长度大于 66560（含最大帧长 + 1 和 `u32::MAX`） | 返回协议错误，不产出帧 |
| 最小帧 | 长度字段为 0 的单字节 payload | 返回一帧 |

- 同一测试模块还覆盖 `encode_frame` 拒绝空载荷和超长载荷，以及 DNS/TCP、TLS 握手和 Hello 的失败/超时分类、TLS 先于 Hello 和 bootstrap 共享预算。
- 联调侧至少验证实际连接上的连续收发、心跳与业务帧交错时不丢帧、不串帧。

## 故障与清理

`docs/protocols/network` 只定义 session / connection / route 失效事实。当前 `rust-cli` 的宿主策略是：

- `rust-cli` 弹出/拔出/删盘时关闭目标逻辑会话：`DiskSession::close()` 停止数据面并唤醒等待、解除绑定、从运行时摘除，清理该会话的 wire 会话，并在连接存活时发送该会话的 `NormalClose` 通知；只有该连接不再有逻辑会话（含打开中）、清理操作和租约时才回收物理连接
- 收到 `RemoteSessionClosed(RouteLost)`：`reconnect=true` 时宿主不标记拔盘，由 `network-core` 清除对应逻辑会话绑定并在当前存活连接上重新执行 auth/open/negotiate/resume/describe；`reconnect=false` 时终止并清理对应盘
- 收到 `RemoteSessionClosed(GatewayShutdown)`：结束当前物理连接代次；自动重连会话等待新代次恢复，固定会话终结
- 收到其他终态 `RemoteSessionClosed`：终止对应逻辑会话，由宿主清理该盘
- 会话级损坏（读写响应状态/解码/长度/格式非法、协商/恢复/描述超时、暂停顺序违规、会话控制响应非法）：只关闭目标逻辑会话，在连接存活时发送目标会话 `ProtocolError` 关闭通知，不关闭物理连接；`reconnect=true` 的目标盘清除绑定后在当前存活连接上自动恢复，`reconnect=false` 的盘进入终态并清理
- 连接级损坏分两类：
  - 不可自动恢复：Hello 协议失败、TLS 握手/证书/主机名校验失败、传输层帧长度错误、协议头或 opcode/session 配对错误、认证或开盘响应体非法、心跳非 OK 或非法 body、TLS record 处理失败、非法通知或服务端请求帧；结束连接并把受影响的已发布逻辑会话置为终态，停止该端点自动恢复
  - 可自动恢复：DNS/TCP 失败或超时、TLS 握手超时、Hello I/O 超时、心跳超时、认证/会话打开超时、网络断开、GatewayShutdown；结束当前连接代次，固定会话终结，`reconnect=true` 的会话保留挂载对象并等待端点建立新代次恢复
- DNS 解析、TCP、TLS 握手和 Hello 共用 5 秒 bootstrap 预算；认证、会话打开、描述、重协商和恢复的每笔控制请求各有 5 秒预算；`SessionPause` 无超时
- 自动恢复时元数据只比较 `disk_size_bytes` 和 `read_only`；`backend_id` 允许随 storer 重启变化并从新的 `SessionDescribe` 更新
- 关闭整个运行时（`close_all`）直接停止全部会话并硬断所有 TCP/在途连接尝试，不发送会话关闭通知，也不等待对端确认；并发调用等待关闭完成后返回
- `NetworkMedia` 读写遇到终态错误时：触发 invalidation handler，标记该盘等待清理，然后卸载

固定边界：

- 不跨物理代次复制旧 `auth_id`、wire `session_id` 或 pending request
- 不静默重复提交未确认的写请求；读请求可在新绑定上等待重试，写请求返回错误
- 端点空闲回收由运行时统一判断：只有当该端点没有逻辑会话（含打开中）、没有清理操作、也没有 host 持有的 `EndpointLease` 时，`close()`/租约释放/清理结束路径才关闭连接并移除端点；不存在独立 idle sweeper
- 宿主只通过 `NetworkRuntime` 打开/关闭会话，并用 `EndpointLease` 保持端点使用；端点租约由 `EndpointLease` 的 Drop 自动释放，不调用 per-endpoint handler 或单独释放连接、注销会话
- 会话级损坏和 compact 刷新遵循会话级串行控制事务；恢复握手未提交 Ready 前，刷新不能提前返回成功，也不能提交旧广告版本；刷新前的广告版本校验失败和写路径的本地编码失败不触发损坏关闭，不发 `ProtocolError` 通知

### 数据面超时边界

数据面读写不做超时：`DiskSession::read_at` / `write_at` 只检查会话可用性（等待绑定、读内重试），不构造单笔 I/O 的 deadline，也不设绑定等待预算。`ensure_usable()` 只服务于显式要求“此刻可用”的调用方，返回当前状态；`wait_until_available()` 用于阻塞等待可用/关闭/终结结果，等待本身无单笔预算。

固定边界：

- **数据面不做超时。** 慢链路的大读可能耗时很长且无法预估；每一笔 I/O 最终会完成，或者随会话关闭失败返回。给数据路径加超时只会把正常的慢 I/O 误判为故障；发送队列满也只等待容量。
- **链路活性由心跳 / 保活证明**，不由单笔读写耗时推断。heartbeat 超时才意味着连接代次失效，读写耗时长本身不是故障信号。
- **会话关闭会让在途 I/O 失败并返回**，所以资源回收依赖“关闭会话”，而不是“单笔读超时”。关闭路径负责清理 binding、唤醒等待者并让剩余请求带错误返回。
- 读内重试只在自动重连会话遇到会话不可用或连接断开时继续等待新 binding；不因为等待时间长而返回失败。写请求不自动重发，未确认的写返回错误。

AppKernel 在拆盘 / 停机时等待宿主回调排空同样是无期限的，说明见 [驱动与 AppKernel 的停机与拆盘边界](../driver/README.md#停机与拆盘边界)。

## 诊断观测

共享 `network_core` 只提供与具体记录器无关的只读数字快照，不依赖 YDDR，也不负责创建 incident 或写日志。`rust-cli` 负责把 connection、transport、session 快照映射成 YDDR 产品事件和 incident。

YDDR 的 provider、incident、sampler 和容量规则见 [YDDR 运行时](../yddr/runtime.md) 与 [容量与聚合](../yddr/capacity.md)；CLI 命令差异见 [rust-cli README](./README.md#诊断记录)。
