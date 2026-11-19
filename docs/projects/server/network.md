# Server Implementation

## 定位

本文档只描述当前 server 侧实现约定。

它承接 `docs/protocols/network` 没有定义的 server 侧策略，包括：

- 程序职责与运行形态
- gateway 内部来源状态
- storer 的注册、watchdog 与重连策略
- `whole` 的内嵌网关方式
- 当前 bootstrap payload、metadata 来源与 `backend_id` 生成约定

## 程序关系

当前程序关系固定为：

```text
程序 gateway
程序 storer(role=storer | whole)
```

这里要区分：

- `gateway` 是独立程序
- `storer` 是独立程序
- `storer` 程序只有两个运行形态：
  - `role=storer`
  - `role=whole`

不再把 `gateway` 和 `storer role` 混写成同一层级的“角色枚举”。

## 当前三种运行形态

### gateway 程序

职责固定为：

- 对 client 提供 `optional TLS -> Hello -> transport -> auth -> session -> data plane`
- 接收外部 storer 的 `Hello -> transport -> StorerRegister`
- 持有 route / auth grant / session 三张来源表
- 负责 route 选择、认证、会话建立、共享数据面代理、notice bridge 与故障传播

### storer 程序 `role=storer`

职责固定为：

- 打开本地介质
- 主动连接 gateway
- 发送 `Hello -> transport -> StorerRegister`
- 在 route connection 上承接 `SessionOpen / SessionPause / SessionResume / CompactRenegotiate / SessionDescribe / ReadAt / WriteAt / SessionCloseNotice`
- 在 `rw` 写入 committed 后，向受影响 `ro session` 发 `SessionDataChangedNotice`
- 维护 gateway 主动喂狗的 `LinkHeartbeat` watchdog

当前共享导出约定为：

- `claim_code_rw` 总是对应一个 `rw` 导出
- `claim_code_ro` 非空时再额外对应一个 `ro` 导出
- `role=storer` 会为这两个导出分别维护独立 route connection
- 两条 route connection 背后仍可共用同一个本地 backend

它不负责：

- 对 client 监听
- 对外暴露 client-facing `Hello`
- 内嵌 gateway client-facing 能力

### storer 程序 `role=whole`

职责固定为：

- 打开本地介质
- 内嵌 gateway core
- 对 client 暴露 client-facing 监听口
- 固定把 route 路由到自己的本地导出集合

约束固定为：

- `whole` 对 client 仍走 `optional TLS -> Hello -> transport -> auth -> session -> SessionDescribe -> data plane`
- `whole` 的 metadata 来源和 `data changed` 决策来源仍在自己的 storer/backend 侧
- `whole` 不对其他 storer 暴露 storer listener
- `whole` 不走外部 `StorerRegister` 网络注册
- `whole` 的本地 route 注册表里只承载自己的本地导出
- 当前本地导出固定为：
  - 一个 `rw` 导出
  - 可选一个 `ro` 导出

## gateway 当前角色模型

当前 gateway 的角色固定为混合模型：

- 控制面
  - `AuthStart / AuthFinish / SessionOpen / ConnHeartbeat`
- 共享数据面代理
  - `SessionDescribe / ReadAt / WriteAt`
- 生命周期 notice bridge
  - `SessionDataChangedNotice / SessionCloseNotice`

固定约定：

- gateway 保留控制面职责
- gateway 不再为 `SessionDescribe / ReadAt / WriteAt` 发明第二套本地业务 body 语义
- gateway 对共享数据面只做：
  - session 映射
  - request 映射
  - route 发送与接收
- gateway 对 notice 既可以桥接，也可以在本地故障路径中合成 close

## 当前第一版非目标

当前主线不做以下事情：

- client 直连 storer
- 一个 storer 进程承载多个彼此独立的本地 backend
- locator
- 分片
- 多副本
- route 失效后自动恢复既有 `auth_id` / session
- client-facing session 自动续活
- 历史协议兼容桥

## 来源状态

### gateway 来源

gateway 唯一的控制来源固定为：

- `route_registry`
- `auth_grant_registry`
- `session_registry`

它们只承载路由、授权和会话映射，不再承载 metadata snapshot。

### `route_registry`

表示可用 route，至少承接：

- `disk_id`
- `route_connection_id`
- `auth_verifier`
- `route_state`

当前约束：

- 一个 route connection 只绑定一个 `disk_id`
- 同一时刻一个 `disk_id` 只允许一个活跃 route
- 当前一个 storer 进程可围绕同一个本地 backend 暴露一组本地导出：
  - 必有一个 `rw disk_id`
  - 可选一个 `ro disk_id`

### `auth_grant_registry`

表示 `auth_id` 来源，至少承接：

- `auth_id`
- `client_connection_id`
- `disk_id`
- `expire_at`
- `grant_state`

### `session_registry`

表示 client 可见 session 来源，至少承接：

- `gateway_session_id`
- `client_connection_id`
- `route_connection_id`
- `storer_session_id`
- `disk_id`
- `session_state`

### storer 来源

metadata 与 `data changed` 决策来源固定在 storer/backend 侧：

- `SessionDescribe` 的返回内容由 storer 直接生成
- `rw committed` 后哪些 `ro session` 需要收到 `SessionDataChangedNotice`，由 storer 直接决定
- gateway 不保存 metadata snapshot
- gateway 不维护 backend 分组表

## 本地 backend 与首次初始化

- 本地 backend 的介质由 `storage_file_path` 或 `ram_size` 二选一决定，两者互斥且恰好一个：
  - `storage_file_path`：已初始化的非零大小文件；
  - `ram_size`：内存盘，单位 MB，不落盘。
- 首次运行只看 `config.toml` 是否存在；不存在才生成模板，已存在则按现有配置加载，不再交互式提问。
- `claim_code_ro` 可以删除以关闭只读导出。

## metadata 与 `backend_id` 当前约定

当前项目采用单一来源原则，metadata 路径固定为：

```text
client SessionDescribe(gateway_session_id)
  -> gateway 查 session_registry
  -> gateway 代理 SessionDescribe(storer_session_id)
  -> storer 直接返回 metadata
  -> gateway 原样回给 client
```

当前最小 metadata 集固定为：

- `disk_size_bytes`
- `read_only`
- `backend_id`

其中：

- `backend_id` 由 storer 在程序启动时为本地 backend 临时生成
- 同一个本地 backend 下的 `rw` 和 `ro` 导出必须共用同一个 `backend_id`
- `backend_id` 不要求跨重启保持不变
- `backend_id` 不进入 route registry
- `backend_id` 不进入 auth grant
- `backend_id` 不进入 gateway session registry

因此当前不做：

- `SessionOpen` 顺带返回 metadata
- gateway 本地回答 `SessionDescribe`
- route metadata 与 session metadata 双份维护

## 当前 bootstrap 约定

当前 server bootstrap 约定固定为：

- `HelloRequest` 与成功 `HelloResponse` body 均为空，不再携带 capability
- listener 同时配置 cert/key 时，在 TCP 后先完成 TLS，再在 TLS 流内处理 Hello；两者都不配置时直接在 TCP 流内处理 Hello
- 最低 TLS 1.2，同时允许 TLS 1.3
- TLS 文件路径只来自可执行文件同目录的 `config.toml`；相对路径按该配置文件目录解析，启动时加载失败则直接退出
- gateway `[client]` 与 storer `[whole]` 固定不请求客户端证书
- gateway `[storer].tls_ca_file_paths` 为空时使用单向 TLS；非空时只用这些配置 CA 验证 storer 客户端证书并启用 mTLS
- storer `[storer].tls_enabled` 是拨号端唯一 TLS 开关；仅开启时才从系统 CA 池开始、追加 `tls_ca_file_paths` 并加载可选 cert/key

cert/key 单独配置或启动期 PEM 加载失败都会在程序进入监听/拨号循环前失败；顶层日志输出到 stdout，并以非零状态退出。

## 当前认证约定

gateway 当前实现策略为：

- `AuthStart` 生成 connection-bound challenge token
- challenge TTL 当前为 `30s`
- `algo_version = 1`
- 认证材料按 `HMAC-SHA512(key = auth_verifier, msg = salt)` 校验
- 认证失败时当前 gateway 采用随机 `2..5s` 延迟失败路径

当前 storer / whole 侧认证材料约定为：

- claim code 至少 `80` 个字节
- 前 `16` 字节对应 `disk_id`
- 整个 claim code 字节串计算 `SHA512` 得到 `auth_verifier`
- storer 注册时上传的是 `auth_verifier`，不是原始 claim code
- gateway 不保存原始 claim code，只保存 route 侧认证材料

当前 challenge token 的内部编码约定为：

- version
- `connection_id`
- `expire_at`
- `disk_id`
- `salt`
- `HMAC-SHA512` 完整性标签

也就是说，token 当前同时绑定 connection、目标盘、随机盐和过期时间。这个结构属于 gateway 实现细节，不在 `docs/protocols/network` 展开。

## `SessionOpen` 当前 server 约定

当前 server 文档对 `SessionOpen` 规定如下：

- network 协议层只定义 `auth_id -> session_id`
- gateway 成功时返回 `OK + session_id`
- 当前 gateway 成功响应不额外携带业务负载
- metadata 一律走后续 `SessionDescribe`

失败面当前规定为：

- `docs/protocols/network` 不定义统一 open-failure 业务语义
- 当前项目把 open 失败视为 server 自己的 reject / failure
- 若某个 storer 策略选择拒绝新的 open，gateway 当前返回实现自定义状态码 `0x1202`
- 当前 `0x1202` 的项目语义是 `open rejected`
- 当前 reject response body 为空
- open reject 不消费 `auth_id`
- 被 reject 的 `auth_id` 继续保留，直到后续 open 成功、授权过期、connection 关闭或 route 被撤销

也就是说，open 失败的具体业务含义属于 server 实现约定，不再写进 network 协议。

## 会话暂停、恢复与压缩重协商当前约定

- `SessionOpen` 成功时，gateway 和 storer 都把该 session 记为 Paused + compact 版本 `0`
- client 的 `CompactRenegotiate` 经 gateway 转发到 storer；storer 选版本并安装，gateway 把同一版本记录到该 session 的 client-facing 连接上
- `SessionPause` 到达时，gateway 先停止该 session 的 normal 输出，再转发给 storer
- storer 收到 `SessionPause` 后停止接受该 session 的新数据请求，并等待已准入的数据任务完成；gateway 也等本连接已准入的数据任务把响应排入 writer，再返回 PauseAck
- 重协商响应返回 client 前，gateway 把该 session 已排队但未发送的普通读响应帧从压缩结果改写为 raw；storer 对自己的 normal 队列做同样处理
- 重协商成功后新进入队列的请求使用新版本
- `SessionResume` 成功后，两端恢复该 session 的 normal 输出

## gateway-storer route 约定

当前 gateway 程序对外 route 逻辑固定为：

- 外部 storer 主动连接 gateway
- 先完成连接级 `Hello/bootstrap`
- gateway 验证 `gateway_token`
- 注册成功后，把这条连接视为 route connection
- `gateway -> storer` 的 `SessionOpen` 不再带 `disk_id` 或 `auth_id`
- `gateway -> storer` 的 `SessionDescribe / ReadAt / WriteAt` 只按 `storer_session_id` 与 `request_id` 做 route proxy

固定主链为：

```text
TCP
  -> optional TLS
  -> Hello/bootstrap
  -> transport
  -> StorerRegister
  -> SessionOpen / SessionPause / SessionResume / CompactRenegotiate / SessionDescribe / ReadAt / WriteAt / SessionCloseNotice
```

当前 `role=whole` 的固定路由约定为：

- 不走外部 storer 网络边
- 内嵌 gateway 通过本地 backend / export 固定路由到自己
- client 看到的仍是 client-gateway 协议

## 当前数据面转发约定

当前 gateway 的数据面职责固定为：

1. 接收 client 侧 `gateway_session_id`
2. 查本地 `session_registry`
3. 还原 `(route_connection_id, storer_session_id)`
4. 改写上游 `request_id / session_id`
5. 把结果或 notice 回传给 client

其中共享数据面代理固定覆盖：

- `SessionDescribe`
- `ReadAt`
- `WriteAt`

其中 lifecycle notice bridge 固定覆盖：

- `SessionDataChangedNotice`
- `SessionCloseNotice`

当前不做：

- 缓存盘数据
- 为共享数据面改写第二套成功/失败业务语义
- 为共享数据面重建第二套 body 形状
- 替 client 做跨请求重组
- 缓存 metadata snapshot
- 按 backend 做 fanout 决策

## 当前连接层发送优先级约定

当前 server 侧的连接层发送调度已经统一收成“双队列 + 控制帧优先”模型：

- `sessionio.Runtime` 与 `gateway -> storer` RPC writer 当前统一使用 `sessionio/writer.PriorityWriter`
- 当前正在发送的 payload 不打断；writer 只在下一帧选择时先取 `urgent`，再取 `normal`
- `sessionio` 选出完整 payload 后交给 `frame.WriteFrame`；`frame` 只写长度和 payload，不做优先级或业务判断

当前 server 侧数据面并发固定为：

- 每个连接固定 8 个 data worker（`dataWorkerCapacity`）
- data admission 队列容量为 64（`dataPipelineCapacity`）
- 同一 session 的读可以并行；写保持单飞，并等待该 session 已准入的读排空
- 心跳 lane 容量 8，lifecycle lane 容量 16

当前 server 侧控制帧发送约定固定为：

- handler 产生的控制 response 统一经 `sessionio.Runtime.WriteResponsePayload(...)` 写回，由会话层判定是否进入 `urgent`
- `client-gateway` 边上的 `AuthStart`、`AuthFinish`、`SessionOpen`、`SessionDescribe`、`SessionPause`、`SessionResume`、`CompactRenegotiate`、`ConnHeartbeat` response，以及 `SessionCloseNotice`，当前都按 `urgent control` 发送
- `gateway-storer` 边上的 `StorerRegister`、`SessionOpen`、`SessionDescribe`、`SessionPause`、`SessionResume`、`CompactRenegotiate`、`LinkHeartbeat` response，以及 `SessionCloseNotice`，当前都按 `urgent control` 发送
- `gateway -> storer` 主动发起的 `StorerRegister`、`SessionOpen`、`SessionDescribe`、`SessionPause`、`SessionResume`、`CompactRenegotiate`、`LinkHeartbeat` request，当前也走 `urgent control`
- `ReadAt`、`WriteAt`、`SessionDataChangedNotice` 继续走普通发送序列

当前异步 notice / 转发链的约定固定为：

- `gateway -> client` 的 `SessionCloseNotice` 走 `urgent control`，`SessionDataChangedNotice` 走普通发送
- `whole -> client` 的 `SessionCloseNotice` 走 `urgent control`，`SessionDataChangedNotice` 走普通发送
- `storer -> gateway` 的 `SessionCloseNotice` 走 `urgent control`，`SessionDataChangedNotice` 走普通发送
- `storer -> gateway -> client` 转发链上，控制 response 会在两跳都保持 `urgent control`；`ReadAt / WriteAt` response 仍保持普通发送

异步 notice 的输出准入不等待物理 frame 完成：普通 data-changed notice 或 urgent close notice 在对应输出预算耗尽时立即结束目标连接。普通数据 response 和主动 RPC 仍可等待队列容量；任何 frame 一旦开始物理发送，都必须整帧发送完成。

这一轮不做：

- heartbeat 合并、覆盖发送或单槽位去重
- 为极差网络保活

若链路已经慢到单个 `64 KiB` frame 的发送都能逼近 watchdog 窗口，则当前项目直接视为这条链路不适合继续承载网盘服务。

## `data changed` 当前约定

当前共享盘的 `data changed` 路径固定为：

```text
rw client WriteAt
  -> gateway
  -> rw storer session
  -> backend committed
  -> storer 找到受影响 ro session
  -> storer 向 gateway 逐个发送 SessionDataChangedNotice(storer_session_id)
  -> gateway 查 session 映射
  -> gateway 向目标 client 转发 SessionDataChangedNotice(gateway_session_id)
```

固定约束：

- `data changed` 决策只在 storer/backend 侧发生
- gateway 只做 session 映射与 notice bridge
- gateway 不按 `backend_id` 维护 fanout 表
- 若目标 client 已离线或 session 已失效，gateway 按幂等忽略
- `SessionDataChangedNotice` 不触发 server 侧 session 清理

## 心跳与故障传播

### client-gateway

当前 gateway 只接受一种 client connection 心跳：

- `client -> gateway : ConnHeartbeat`

gateway 对 `ConnHeartbeat` 返回控制 response，并按 `urgent control` 发送；除此之外不再派生其他 client 心跳分支。
当前实现还会在 `ConnHeartbeat` 超时后主动断开 client 连接，并按 connection 级清理其名下已打开 session，向各自所属 storer 发 `SessionCloseNotice`。这类 close 属于 gateway 在本地故障路径中的合成 close。

### gateway-storer

当前只有一种 route 心跳：

- `gateway -> storer : LinkHeartbeat`

当前项目策略为：

- gateway 按固定 `5s` 周期主动发送 heartbeat
- storer 必须立即回显 `nonce`，并按 `urgent control` 发送 response
- storer 本地 watchdog 超时阈值当前为 `10s`；超时未收到 heartbeat 时，立即关闭当前 route connection 与其名下 session
- gateway heartbeat response timeout 当前为 `5s`；超时未收到回复时，把该 route 视为死亡连接
- `role=storer` 在 TCP 已连上后，等待 hello 响应的 bootstrap 窗口当前有独立 `5s` 超时
- `role=storer` 在 TCP 已连上后，等待 `StorerRegister` 响应的 bootstrap 窗口当前也有独立 `5s` 超时
- hello 阶段若出现超时、非法 hello、版本不匹配或明显异常响应，当前实现把它视为 bootstrap fatal，直接结束 `storer` 进程，不进入重连循环
- 注册阶段若出现响应超时、非法响应、错误操作码或 register reject，当前实现也把它视为 bootstrap fatal，直接结束 `storer` 进程，不进入重连循环
- `role=storer` 的 route worker 在连接结束后按固定 `5s` 间隔重连
- `rw` 与 `ro` 各自维护独立重连状态机，不做混合重连
- 重连期间只静默失败重连日志，其他日志正常输出

`role=whole` 的本地 fixed route 不走外部 `LinkHeartbeat` 网络链路。

### 进程级退出提示

当前 `role=storer` 在 hello / register bootstrap fatal 时，顶层日志约定固定为：

- 疑似不是正常的 gateway，进程已退出

这里故意使用模糊提示，不把底层技术判断直接暴露成唯一用户语义；具体技术原因仍保留在底层错误链中。

### client-gateway watchdog

当前 gateway 对 client connection 的 `ConnHeartbeat` watchdog 阈值为 `10s`。

## storage I/O 取消范围

server 的数据流水线通过 `context.Context` 取消未完成请求，但取消能力取决于
storage backend 是否提供可中断的 I/O 能力：

- `server/internal/storage/file.Backend` 在进入 I/O 前检查 context，并在读写锁等待阶段响应取消。
- backend 若实现 `ReadAtContext` 或 `WriteAtContext`，则对应操作可以在底层能力允许时响应 context。
- 普通 `os.File` 只实现 `ReadAt` / `WriteAt`。一旦进入这两个系统调用，Go 没有可移植的强制中断接口；连接关闭或 context 取消不能保证它们立即返回。
- 普通文件 I/O 返回后，上层仍会检查 context 并丢弃已取消请求的 response。对 write 来说，如果写入已经提交完成，`writeCommittedHook` 仍然执行，不能把“response 被取消”解释成“磁盘写入未发生”。
- 不通过额外 goroutine 包裹普通 `os.File` 来伪造取消能力。这样只能把阻塞 syscall 泄漏到后台，并且无法可靠判断写入是否已经提交。

因此，连接运行时的取消语义固定为：停止排队、停止生成可回传的 response，并结束连接状态；storage 的提交语义由 backend 返回的实际 I/O 结果决定。

## route / connection / session 清理

当前 gateway 在 route 失效后的清理约定为：

1. 撤销该 route
2. 撤销该 route 名下未消费 `auth_id`
3. 结束该 route 名下活跃 session
4. 对仍在线的 client 发送 `SessionCloseNotice`
5. 清理本地映射

当前 gateway 在 client 连接失效后的清理约定为：

1. 断开该 client 连接
2. 结束该 connection 名下活跃 session
3. 对这些 session 所属 route/storer 发 `SessionCloseNotice`
4. 清理本地映射

当前 storer 在 connection 结束后的约定为：

- 关闭该 connection 名下本地 session
- 结束本地 route runtime
- `role=storer` 由对应 route worker 进入下一轮重连

## `whole` 的 client-facing 结果

`whole` 虽然内嵌 gateway，但对 client 暴露的仍是标准 client-gateway 协议。

因此：

- client 不需要知道对端是独立 gateway 还是 `whole`
- `whole` 对 client 的心跳超时与连接失效，按 gateway 的 client-connection 语义处理，只关闭该条连接和其名下 session，不结束整个进程
- `whole` 内部本地导出或 shared backend 失效时，也必须映射成标准 session / connection 失效结果
- `whole` 内部 metadata 来源与 `data changed` 决策路径，与独立 storer 模式保持同一语义
- 对 client 的故障表达仍通过已有状态码与 `SessionCloseNotice` 完成
