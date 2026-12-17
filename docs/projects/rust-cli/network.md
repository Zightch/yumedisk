# rust-cli Client

## 定位

本文档只描述 `rust-cli` 宿主侧的挂载、唯一性、清理和 `host-media` 使用约定。

协议字段、连接复用、认证/开盘/描述、发送调度和压缩版本以 [`docs/protocols/network/`](../../protocols/network/README.md) 为准；compact 版本与接入语义见 [`compact/docs/integration.md`](../../../compact/docs/integration.md)。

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
      -> endpoint[server_url]
      -> logical session[logical_session_id]
    -> MountedNetworkDisk[*]
      -> DiskSession
      -> NetworkMedia
```

职责划分：

- `NetworkRuntime` 由共享 `network-core` 提供，负责 endpoint、物理连接、generation、逻辑 session 和重连。`CliHost` 不复制这些状态机。
- `MountedNetworkDisk` 是 `NetworkMountRegistry` 中一条已挂载记录，承接 `server_url`、`disk_id`、`remote_backend_id`、`DiskSession`、`disk_size_bytes`、`read_only` 和 `cache_enabled`。
- `NetworkMedia` 由 `windows/host-media` 提供，是真正挂到 backend 的网络盘介质视图；它只持有数据路径和 invalidation 分发器，不负责认证、建连、心跳或重连。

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

认证材料格式、压缩版本广告集合和重协商时序由协议与 compact 文档定义，宿主只传当前 cache/压缩档位。

## 唯一性约定

当前 `rust-cli` 对同一 gateway 地址上的网络盘冲突规定如下：

- `(server_url, remote_disk_id)` 相同则拒绝
- `(server_url, remote_backend_id)` 相同则拒绝

直接结果：

- 不允许同时添加同一 backend 的 `rw` 和 `ro`
- 不允许同时添加同一 backend 的多个 `ro`
- `remote_backend_id` 只参与本地重复拒绝，不参与协议建连、认证或开会话

## runtime 命令面与缓存开关

当前 `rust-cli shell` 的相关命令面固定为：

- `auth <server_url> <claim_code> [devid=<id>|<id>] [cache=<true|false>] [rocache=<true|false>] [reconnect=<true|false>]`
- `cc [fifo=<n>] [lru=<n>] [flushio=<n>] [block=<bytes>] [scan=<ms>] [ttl=<ms>] [flushlimit=<bytes>] [flushbatch=<bytes>] [readahead=<bytes>] [bigread=<bytes>] [bigwrite=<bytes>]`
- `nc [compress=<true|false>]`
- `debug capture start [path=<file>]`
- `debug capture stop`
- `debug capture status`

`debug capture` 只在当前 `rust-cli` 进程内生效：

- `TracingMedia` 只包网络盘，记录 `Media::read_locked` / `write_locked` 收到的
  系统读写请求；cache 内部的 `LoadRemote`、flush 拼块和 flush 范围提交不在这里
  记录，需要用服务端 pcap 对比。
- `start` 不写 `path=` 时，默认写到系统临时目录的
  `yumedisk-diskcap-<unix-ns>.ydcap`。
- `debug capture start|stop|status` 的输出固定带 `error=...`：`-` 表示没有错误；
  非 `-` 表示采集写或收尾 flush 失败，此时输出的 `records` / `payload_bytes`
  不代表完整落盘。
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
- `auth` 省略 `rocache` 时默认 `false`；只读盘继续走 Direct，不构建 cache
- `rocache=true` 仅在远端 `read_only == true` 时生效，通过
  `NetworkMedia::bind_with_cache_policy` 强制只读盘进入 `CachedRw` 读缓存；
  `write_locked` 仍在入口按 `read_only` 拒绝，cache 不会接受写。这个开关仅用于
  `rust-cli` 开发者验证系统读写经过 cache 后会变成什么，不是产品只读缓存；
  `tauri-client` 不暴露，也不承诺跨盘或其他会话修改远端后本地缓存会失效，或系统
  重读一定拿到新值。产品默认只读盘仍走 `Direct`。
- 只读 `rocache` 的 `data-changed` 通知只转发给驱动，不做本地缓存失效
- TLS 只由目标 `server_url` 的 scheme 决定：`zydn` 为明文，`zydns` 为 TLS before Hello
- network-core 使用 `rustls-native-certs` 加载系统 CA 池，并按 endpoint 主机名或 IP SAN 校验证书
- 连接池按规范化 `server_url` 隔离，`zydn` 与 `zydns` 不会静默复用同一连接
- `cc` 只修改“后续新建 network mount”使用的默认 cache 参数
- 已经建好的 `NetworkMedia` 不会因为后续执行 `cc` 而重新构建或热切换 cache
- 若当前挂载最终没有进入 cache 路径，则 `cc` 参数对该挂载不生效
- 默认 cache 参数不在本文重复，唯一默认参数表见
  [cache 运行约束](../cache/runtime-constraints.md#默认值)；`cc` 的完整字段语法见上文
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
- `debug_network_mount` / `mounted ...` 输出中的 `cache_enabled` 表示这次挂载最终是否真的进入 `CachedRw`

`CachedRw` 路径固定约定为：

- 默认只在 `metadata.read_only == false && auth cache=true` 时接入 `cache`；
  `auth rocache=true` 是只读盘仅供开发者验证的例外，不进入 `tauri-client`
- 接入 `cache` 时使用当次 bind 时刻的 `cc` 默认参数
- `cache` 右侧 `DiskSessionAtIo` 接受任意 offset/length；实际容量按 cache block size 视为一个向上对齐后的逻辑尾块，仅用于块装载和短尾读写
- 命中最后一个不足整块的尾块时，读路径只拉取实际前缀并在本地补 `0`；写路径只推送实际前缀，超出实际 EOF 的尾部直接丢弃
- `rw` 路径的 `write_locked()` 成功，只表示本地 cache 已接受写入，不再等价于远端已经确认写成功
- 若后续 flush 失败，包括最后短尾块的实际前缀写失败，当前项目不把这个延迟失败再追到 kernel，也不额外提供解释或恢复语义

`NetworkMedia` 的 I/O 越界检查、单次共享数据面长度限制和拆片见 [data-plane](../../protocols/network/data-plane.md)；宿主只使用 `windows/host-media` 暴露的 `NetworkMedia` 接口。

## 运行时结构与批次推进

`BackendRust` 的托管队列对外是单元素 `poll_*`，批量语义由调用方拥有。`BackendContext::run_signal_loop` 每轮先把响应队列和会话通知队列的当前积压收完；两条队列都空时才用 `AkWaitResponse` 阻塞等待响应队列事件，不用固定周期 `Sleep` 轮询。`AkResponseQueuePush` 入队时 `SetEvent`、出队到空时 `ResetEvent`，从收完到进入等待之间到达的响应不会丢唤醒。

`rust-cli` 和 `tauri-client` 共享的 `network_core` 运行时结构固定为：

- transport 由单个常驻 I/O owner 独占 socket 与 TLS 状态；业务连接阶段使用非阻塞 socket，由 `mio` readiness 同时推进读写，发送入队通过 `Waker` 唤醒 poll，不允许先清空发送队列再读 socket。
- TLS 热路径使用显式 I/O pump：可读时依次推进 `read_tls`、TLS record 处理和明文 frame 解码，可写时依次推进明文写入与 `write_tls` 密文排空；不把 socket 等待隐藏在 TLS stream 包装内。
- physical writer 每次只持有一个完整 frame，按 heartbeat、urgent、normal 选择下一帧；当前 frame 的明文与对应 TLS 密文未全部送入 socket 前不可切换。`close` 同时关闭队列、唤醒 poll 并 shutdown socket，使常驻 owner 确定退出。
- `NetworkRuntime` 是 endpoint、connection generation、logical session 与 wire binding 矩阵的唯一 owner。同 endpoint 的 acquire 由一个推进者串行建立连接，不同 endpoint 可并行；active acquire 使用 RAII 租约阻止 idle release。
- `SessionCloseNotice(RouteLost)` 只暂停命中的 session，并在当前在线 connection 上重新执行 auth/open/renegotiate/resume/describe；不得关闭或换代同 endpoint 的物理 connection。恢复期间发生 transport 故障时才提升为一次 endpoint 重连。
- session 恢复请求与 coordinator 条件变量使用同一 runtime 互斥锁发布；worker 退出标志在 session 注册使用的同一锁序中清除，避免丢唤醒和“已注册但无 worker”。关闭、terminal、旧 generation 或 metadata 不一致的结果只结束对应 logical session。
- gateway 在 `AuthStart` 或 `AuthFinish` 返回 `ErrAuthFailed` 时统一映射为可重试的 `UnauthorizedDisk`，不能把 `AuthStart` 的同一状态遗留为通用协议错误。
- 运行中切换压缩版本时，`DiskSession` 串行执行 Pause、重协商和 Resume。暂停先停止新的读写准入，随后把 Pause 排在已有读写之后。接收线程检查 PauseAck 到达时是否还有未应答的读写。旧响应全部完成本地解码或错误处理后，才允许提交新版本。
- Pause 没有超时。重协商与恢复各有 5 秒响应预算。失败时停止使用原绑定，自动重连会话按当前配置尝试重新建会话。Close 会唤醒等待者并撤回未发送的会话请求。
- client 主动关闭 logical session 时，`SessionCloseNotice` 进入 urgent 队列，并只在同一个 1 秒总截止时间内等待当前完整控制帧交给 socket；该确认只属于 close 路径。
- 异步 notice worker 只在锁外执行跨连接通知；notice 的非阻塞输出准入在预算耗尽时结束目标 connection。close 决策进入 urgent 队列前，唯一 writer owner 会淘汰尚未开始发送的同 session stale data-changed；当前 frame 不可中断。
- `host-media` 的 `NetworkMedia` 由 `network/{media,adopted,cache_io,diagnostics}.rs` 装配，`mod.rs` 只装配；释放路径只保留一层 flush，外层 `Drop` 等 adopted 与 cache 完成后，内层只销毁资源。

`rust-cli` 的后台同步、reaper 和 event reconcile 都是“单次唤醒后处理完当前积压”。诊断 provider 只允许有界 `try_lock`、原子读取和数字转换，不得为了保留诊断对象而延长 Backend、network session 或 cache 生命周期。诊断 sampler 与 incident worker 必须由显式通知响应 stop；生命周期 deadline 到期时保留 worker 供下一次 stop 重试，不做无界 `join`，也不允许未清理 worker 与下一代 session 并存。`rust-cli` 退出与 tauri 同口径：确认后所有盘按 Discard 拆除，不等待 cache/flush，也不依赖网络会话；删盘、reaper 和退出都走冷拔入口。`rust-cli` 退出时先停止 YDDR，再销毁 `CliHost` 持有的 Backend、network 和 cache，这样 final snapshot 在 provider registration 与业务对象仍存活时完成；诊断停止不得持有 `CliHost` 业务互斥锁。

### connection binding 三份表示

同一个 logical session 的连接信息只能有下面三份表示，职责固定：

| 表示 | 职责 | 约束 |
| --- | --- | --- |
| `DiskSession.initial_connection` / `initial_session_id` | 创建时的连接与会话快照 | 只有静态（非 auto-reconnect）会话把它当唯一连接来源；auto-reconnect 会话只把它当创建初值，**读路径不得回退到它** |
| `GatewayRuntime` 的 current 绑定（`RuntimeBinding { connection, generation }`） | auto-reconnect 会话的**权威**连接；一个 runtime 只持有一个物理连接代次 | `DiskSession::active_connection()` 只读它，并用 `is_connected()` 过滤；失效时返回 `None`，等 coordinator 建立新代，不回退初值 |
| `MatrixRuntime.SessionState.binding`（`SessionBinding { generation, wire_session_id }`） | 面向矩阵与诊断的**投影**，按代次和 wire session 定位逻辑 session | 只读投影，不参与连接决策，不作为数据路径或恢复来源 |

固定规则：

- 禁止新增第四份副本；宿主、`host-media` 和 `cache` 不得再缓存一份连接或 wire session id。
- 物理连接代次由 `NetworkRuntime` 持有；endpoint acquire 不分配代次，新连接从 generation 1 起步。
- 代次唯一推进者是 `GatewayRuntime` 内部的重连协调器；endpoint 只保存当前代并校验回调代次，迟到的旧代事件直接丢弃。
- 替换 runtime 时，新代固定为旧 runtime 当前代 + 1，保证新连接不复用旧 runtime 可能仍在派发的代次。

### 帧解码测试范围

`FrameDecoder::push`（`windows/network-core/src/transport_client/frames.rs`）当前没有直接测试；本轮不补自动化测试，回归靠联调与手工验证。这是已决定范围，不是待补缺口。

必须覆盖的边界，后续补测或手工验证都按这份清单判定：

| 边界 | 输入 | 预期 |
| --- | --- | --- |
| 半帧 | 一次 `push` 只给长度头，或不足一整帧 | 返回空帧列表，字节留在缓冲，不报错 |
| 粘帧 | 一次 `push` 含两个及以上完整帧 | 按序返回全部 payload，缓冲推进到最后一帧之后 |
| 跨帧残留 | 前一帧尾部与后一帧头部在同一次 `push` | 前一帧完整取出，后一帧的剩余字节留待下次 `push` 补齐 |
| 非法长度 | 声明的 payload 长度小于 1 或大于 66560 | 返回 `PayloadOutOfRange`，不产出帧 |
| 帧尾不足 4 字节 | 剩余 1 到 3 字节，不足以构成下一帧头 | 不消费、不报错，等下一次 `push` |

- 上述边界只作为回归清单；本轮不派发补测试任务，也不按测试覆盖原则检查该函数。
- 联调侧至少验证真实连接上的连续收发、心跳与业务帧交错时不丢帧、不串帧。

## 故障与清理

`docs/protocols/network` 只定义 session / connection / route 失效事实。当前 `rust-cli` 的宿主策略是：

- session 被主动关闭时：直接卸载并清理该盘
- 收到 `SessionCloseNotice(RouteLost)` 时：`reconnect=true` 只暂停对应 logical session，由共享 `NetworkRuntime` 恢复；同 endpoint 其他盘不受影响
- 收到 `SessionCloseNotice(GatewayShutdown)` 时：进入 endpoint 级自动重连
- 收到其他终态 `SessionCloseNotice`，或 `reconnect=false` 收到 RouteLost 时：只终止并清理对应盘
- connection 断开或 `ConnHeartbeat` 超时时：
  - `reconnect=false` 的 session 沿用失效/清理策略
  - `reconnect=true` 的 session 保留挂载对象，清理旧 binding，进入等待并由 coordinator 自动恢复
- `NetworkMedia` 读写遇到终态错误时：触发 invalidation handler，标记该盘等待清理，然后卸载

当前不引入：

- 跨物理 generation 复制旧 `auth_id`、wire `session_id` 或 pending request
- 对未确认的写请求无条件重复提交

connection 清理工作当前只发生在 session 关闭路径。固定规则：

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

### 数据面超时边界

数据面读写不做超时：`DiskSession::read_at` / `write_at` 只检查会话可用性（等待绑定、读内重试），不构造单笔 I/O 的 deadline，也不设绑定等待预算。`ensure_currently_usable(timeout)` 只服务于显式要求“此刻可用”的调用方，不属于数据路径。

固定边界：

- **数据面不做超时。** 慢链路的大读可能耗时很长且无法预估；每一笔 I/O 最终会完成，或者随会话关闭失败返回。给数据路径加超时只会把正常的慢 I/O 误判为故障，增加系统不稳定性。
- **链路活性由心跳 / 保活证明**，不由单笔读写耗时推断。heartbeat 超时才意味着连接代次失效，读写耗时长本身不是故障信号。
- **会话关闭会让在途 I/O 失败并返回**，所以资源回收依赖“关闭会话”，而不是“单笔读超时”。关闭路径负责清理 binding、唤醒等待者并让剩余请求带错误返回。
- 读内重试只在连接断开 / 会话不可用时继续等待新的 binding；不因为等待时间长而返回失败。写路径与读路径共享同一套无期限语义。

AppKernel 在拆盘 / 停机时等待宿主回调排空同样是无期限的，说明见 [驱动与 AppKernel 的停机与拆盘边界](../driver/README.md#停机与拆盘边界)。

## 诊断观测

共享 `network_core` 只提供与具体记录器无关的只读数字快照，不依赖 YDDR，也不负责创建 incident 或写日志。`rust-cli` 负责把 connection、transport、session 快照映射成 YDDR 产品事件和 incident。

YDDR 的 provider、incident、sampler 和容量规则见 [YDDR 运行时](../yddr/runtime.md) 与 [容量与聚合](../yddr/capacity.md)；CLI 命令差异见 [rust-cli README](./README.md#诊断记录)。
