# Server Implementation

## 定位

本文档只描述当前 server 侧实现约定：程序职责与运行形态、来源表、注册状态和实现策略。

协议命令、时序、认证、转发、心跳和发送调度统一以 [`docs/protocols/network/`](../../protocols/network/README.md) 为准：

- [client-gateway](../../protocols/network/client-gateway.md)
- [gateway-storer](../../protocols/network/gateway-storer.md)
- [auth-routing](../../protocols/network/auth-routing.md)
- [data-plane](../../protocols/network/data-plane.md)
- [transport](../../protocols/network/transport.md)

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

`role` 只用于 `storer` 程序，`gateway` 没有 `role` 配置。

## 当前三种运行形态

### gateway 程序

职责固定为：

- 对 client 提供 client-gateway 入口
- 接收外部 storer 注册
- 持有 route / auth grant / session 三张来源表
- 负责 route 选择、认证、会话建立、共享数据面代理、notice bridge 与故障传播

协议入口与时序见 [client-gateway](../../protocols/network/client-gateway.md) 和 [gateway-storer](../../protocols/network/gateway-storer.md)。

### storer 程序 `role=storer`

职责固定为：

- 打开本地介质
- 主动连接 gateway 并完成注册
- 在 route connection 上承接 storer 侧业务消息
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

- `whole` 对 client 仍走 client-gateway 协议
- `whole` 的 metadata 来源和 `data changed` 决策来源仍在自己的 storer/backend 侧
- `whole` 不对其他 storer 暴露 storer listener
- `whole` 不走外部 `StorerRegister` 网络注册
- `whole` 的本地 route 注册表里只承载自己的本地导出
- 当前本地导出固定为：
  - 一个 `rw` 导出
  - 可选一个 `ro` 导出

## 当前非目标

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

它们只承载路由、授权和会话映射，不保存 metadata snapshot。

### `route_registry`

表示可用 route，当前条目包含：

- `disk_id`
- `route_connection_id`
- `route_target`（注册连接的远端地址）
- `auth_verifier`

当前约束：

- 一个 route connection 只绑定一个 `disk_id`
- 同一时刻一个 `disk_id` 只允许一个活跃 route；同一 `disk_id` 已在另一连接注册时，再次注册返回 `StatusInvalidRequest`
- 当前一个 storer 进程可围绕同一个本地 backend 暴露一组本地导出：
  - 必有一个 `rw disk_id`
  - 可选一个 `ro disk_id`

### `auth_grant_registry`

表示 `auth_id` 来源，当前条目包含：

- `auth_id`
- `client_connection_id`
- `route_connection_id`
- `disk_id`
- `expire_at`

`auth_id` 在 `AuthFinish` 成功时签发，有效期 `30s`；成功 `SessionOpen` 后消费，过期项由后续查询或同一连接下一次签发时清理。

### `session_registry`

表示 client 可见 session 映射，当前记录包含：

- `gateway_session_id`
- `client_connection_id`
- `route_connection_id`
- `upstream_session_id`

会话的暂停状态与压缩版本由各端会话运行态分别持有，不放进这张映射表。

### storer 来源

metadata 与 `data changed` 决策来源固定在 storer/backend 侧：

- `SessionDescribe` 的返回内容由 storer 直接生成
- `rw committed` 后哪些 `ro session` 需要收到 `SessionDataChangedNotice`，由 storer 直接决定
- 配置了 `claim_code_ro` 时，`rw` 写入提交通过 `writeCommittedHook` 唤醒后台 worker；worker 合并唤醒事件，遍历 `ro` 导出的在线会话逐个触发 notifier。`rw` 写响应不等待 notifier
- gateway 不保存 metadata snapshot
- gateway 不维护 backend 分组表

## 注册状态

gateway 的 storer listener 在 bootstrap 后第一笔业务消息必须是 `StorerRegister`。注册处理顺序是：请求头和 body 格式、`gateway_token`、`disk_id` 冲突。

- `gateway_token` 不匹配返回 `StatusAuthFailed`
- 同一 `disk_id` 已在另一连接注册返回 `StatusInvalidRequest`
- 注册成功先写入 route registry，再把成功响应交给 writer，最后把该连接标记为已注册

连接标记为已注册之前，该 route 对 client `SessionOpen` 不可见。注册完成后，这条连接只接受响应和 `SessionCloseNotice` / `SessionDataChangedNotice`；后续请求返回 `StatusInvalidRequest`。未注册时收到响应或 notice、已注册后收到未知 notice，都会直接结束该 route connection。

## 本地 backend 与首次初始化

启动固定分两段：`backend.Prepare` 先解析配置、检查平台/架构/地址宽度、选择格式、打开并校验资源，返回含一种选定访问方式（`storage.Access`：有界内存区域或标准 Go ByteIO）、容量和访问权限的 `Prepared`；随后网络侧才用该结果创建 `Core`、`rw`/`ro` 导出、会话服务、写后通知任务以及监听或注册。`Prepared` 唯一持有底层资源并负责同步与释放，网络侧不打开文件、扫描插件或重新选择映射；交接时校验不能同时提供两种访问方式，也不能两者皆无。后端失败不产生监听、注册、会话或网络 worker；网络局部失败撤销已启动服务后释放后端。

- 本地 backend 的介质由 `storage_file_path` 或 `ram_size` 二选一决定，两者互斥且恰好一个：
  - `storage_file_path`：已存在、已初始化的非零大小普通文件；启动时只打开已有文件（写模式 `O_RDWR`，读模式 `O_RDONLY`），不自动创建文件或父目录，缺失直接失败且不留下空文件；
  - `ram_size`：内存盘，单位 MB，不落盘；校验容量溢出与进程可寻址范围，分配并持有零初始化内存区域，忽略文件格式和 mmap 选项。
- `storage_file_format` 只对文件后端生效，`ram_size` 模式忽略该字段。省略、空值或 `AUTO`（大小写不敏感）表示自动选择：`.img`/`.raw`/无后缀（含最后点后为空）使用内置 `raw`，其他后缀按可执行文件同目录下插件声明的扩展名匹配，不探测文件内容；显式格式名按 mkfs 规则规范化为 ASCII 小写 `[a-z0-9][a-z0-9_-]*`（最长 64），显式指定时忽略路径扩展名。`raw` 始终是 server 内置能力，server 不加载任何大小写变体的 `yumedisk-img.raw` 插件；`auto` 是保留格式名，所有大小写变体的 `yumedisk-img.auto` 插件都直接跳过且不注册扩展名；自动语义只由配置省略/空值/`AUTO` 触发。
- 插件目录固定为可执行文件同目录，不搜索 CWD 或 PATH；只有 `linux/amd64`、`linux/arm64`、`windows/amd64` 支持加载插件，`linux/arm`/`linux/arm_hf` 使用 stub，非 `raw` 文件盘明确报不支持，`raw` 与内存盘照常工作。
- 插件加载与 ABI 校验匹配 `mkfs/include/img/`：校验入口符号、`abi_version=2`、`struct_size`、`open` 指针、扩展名声明（`.` 开头、`[a-z0-9_-]`、最长 32、最多 64 项、重复与冲突）；旧 ABI 插件直接报版本不匹配。坏插件记录后跳过；扩展名冲突按文件名排序保留先者；声明内置 raw 扩展名 `.img`/`.raw` 视为与内置 raw 冲突；显式格式插件缺失或校验失败直接启动失败。插件打开只传 `IMG_OPEN_FLAG_OPEN_EXISTING`、`create_size_bytes=0`，不传创建标志，也不自动带 `SAFE_REPAIR`；`img_instance` 在 64 位平台为 88 字节，管理回调 `resize` / `image_state` / `close` 与嵌入的标准 `byteio`（56 字节，`abi_version=1`）必须齐全；`io.size_bytes` 是唯一公开容量来源。读写直接走嵌入 `byteio` 的 `read_at` / `write_at` 回调，按 ByteIO 精确状态映射到存储层错误。`open` 接收 `img_open_result`（`struct_size=8`，调用前初始化 `image_state=Unknown`），`server/internal/imgplugin` 公开 `ImageState`（`Unknown`/`Clean`/`Repairable`/`Unrepairable`）与 `OpenError{status, image_state}`，失败错误文本保留 `status` 和 `image_state`，`Repairable` 由调用方读取，当前不触发自动修复。
- 插件格式由 `imgplugin` 打开已有镜像并保持实例与模块引用，直接通过 Go 公共 `byteio` 绑定消费 `img_instance` 嵌入的 ByteIO，不经过额外句柄抽象，也不把宿主镜像文件映射成逻辑盘。容量取嵌入 ByteIO 的 `size_bytes`（逻辑盘），为零时启动失败并释放实例与模块。插件提供端负责并发安全；插件调用不可中断。释放时后端先 `flush` 嵌入 ByteIO，再调用管理 `close` 并释放动态模块（引用计数），同步失败不跳过关闭且错误返回给调用方。ByteIO 状态映射为 `storage.ErrOutOfRange`（`INVALID_ARGUMENT`/`OUT_OF_RANGE` 及范围预检）、`storage.ErrReadOnly`（`READ_ONLY` 与只读访问权限）、`storage.ErrIOFailed`（其余状态、短读写与底层错误）。RO 导出的写限制由协议 metadata 和统一访问层共同保留；插件后端本身默认按打开时的访问权限记录，不会因导出角色自动改变。
- `storage_mmap` 只对 raw 文件后端生效，默认 `true`；64 位 Linux/Windows 映射成功时把整文件共享映射作为有界内存区域交付给网络侧；禁用、平台/地址宽度不支持或映射失败时回退到复用同一已打开文件的标准文件 ByteIO，日志记录回退原因。普通文件 ByteIO 检查范围、短读写、只读和同步错误。插件格式始终交付嵌入 ByteIO，不映射宿主文件。镜像大小在打开时确定，运行期间不能被其他进程截断；内存盘忽略该开关。
- 后台释放顺序固定为：停止接收、结束会话与在途访问、停止后台通知任务、排空 `ioGate` 后同步映射/文件/插件 ByteIO，再按序解映射、关闭文件或插件实例并释放模块。同步、解映射和关闭失败合并返回且继续完成后续释放；重复关闭不重复释放资源。不能中断的底层回调返回前，门控不会提前解映射、关闭文件或卸载模块；等待方必须有停止条件，网络侧正常退出会等待会话 runtime 与在途 worker 退出后再释放后端。
- 启动日志输出实际 `format`、`path`、`access`、`source`、`plugin`、`size_bytes`、`read_only`、`mmap_configured` 和 `mmap_actual`，区分配置值与实际访问方式。
- 首次运行只看目标配置文件是否存在（默认是可执行文件同目录的 `config.toml`，可用 `-c` 指定其他路径）；不存在才生成模板，已存在则按现有配置加载，不交互式提问；已存在的配置无效时直接报错，不改写文件。
- `claim_code_ro` 留空或删除整行即关闭只读导出。

## metadata 与 `backend_id` 当前约定

当前项目采用单一来源原则：metadata 由 storer 直接生成，gateway 只做 session 映射与转发；协议语义见 [data-plane](../../protocols/network/data-plane.md)。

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

## 当前 bootstrap 实现策略

- `HelloRequest` 与成功 `HelloResponse` body 均为空
- listener 同时配置 cert/key 时，在 TCP 后先完成 TLS，再在 TLS 流内处理 Hello；两者都不配置时直接在 TCP 流内处理 Hello
- 最低 TLS 1.2，同时允许 TLS 1.3
- TLS 文件路径只来自选定的配置文件（默认是可执行文件同目录的 `config.toml`，可用 `-c` 指定）；相对路径按该配置文件所在目录解析，启动时加载失败则直接退出
- gateway `[client]` 与 storer `[whole]` 不接受 `tls_ca_file_paths` 配置，加载时直接报错；两者固定不请求客户端证书
- gateway `[storer]` 的证书和私钥成对配置时启用 TLS；`tls_ca_file_paths` 为空时使用单向 TLS，非空时用这些 CA 验证 storer 客户端证书并启用 mTLS，此时证书和私钥也必须配置
- storer `[storer].tls_enabled` 是拨号端唯一 TLS 开关；开启时用系统 CA 池加 `tls_ca_file_paths` 验证 gateway，ServerName 取 `gateway_addr` 的 host，并可加载 cert/key 作为客户端证书；关闭时不加载 cert/key/CA

cert/key 单独配置或启动期 PEM 加载失败都会在程序进入监听/拨号循环前失败；顶层日志输出到 stdout，并以非零状态退出。bootstrap wire 规则见 [transport](../../protocols/network/transport.md)。

## 当前认证实现策略

gateway 当前实现策略为：

- `AuthStart` 生成 connection-bound challenge token
- challenge TTL 当前为 `30s`
- `algo_version = 1`
- 认证材料按 `HMAC-SHA512(key = auth_verifier, msg = salt)` 校验
- token 过期、token 非法、route 不存在或 proof 不匹配时，gateway 等待随机 `2..5s` 后返回错误
- 连接阶段为 `idle / authenticating / opening / closed`：`AuthStart` 与 `SessionOpen` 只允许在 `idle` 发起，`AuthFinish` 只允许在 `authenticating`；阶段不符返回 `StatusInvalidRequest` 并保持原阶段，开始执行后的失败回到 `idle`，连接关闭进入 `closed`

当前 storer / whole 侧认证材料约定为：

- claim code 至少 `80` 个字符，只允许 `0-9a-zA-Z`
- 前 `16` 个字符对应 `disk_id`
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

也就是说，token 当前同时绑定 connection、目标盘、随机盐和过期时间。这个结构属于 gateway 实现细节，不在 `docs/protocols/network` 展开；认证时序见 [auth-routing](../../protocols/network/auth-routing.md)。

## `SessionOpen` 当前 server 策略

- gateway 成功时返回 `OK + session_id`，成功响应不额外携带业务负载
- metadata 一律走后续 `SessionDescribe`
- `rw` 导出同一时刻只允许一个未结束会话；新 open 在原会话仍存在，或原会话已关闭但仍有在途 I/O 时，storer 拒绝并返回当前实现状态码 `0x1202`
- `ro` 导出使用共享会话管理器，允许多个并发会话
- `0x1202` 的项目语义是 `open rejected`，reject response body 为空
- open reject 不消费 `auth_id`
- 被 reject 的 `auth_id` 继续保留，直到后续 open 成功、授权过期、connection 关闭或 route 被撤销

协议层不为 open 失败定义统一业务语义；`SessionOpen` 的公共约定见 [client-gateway](../../protocols/network/client-gateway.md)。

## 当前连接层发送优先级约定

通用调度要求以 [`protocols/network` 的连接层发送调度](../../protocols/network/README.md#连接层发送调度) 为准：当前 frame 不打断，控制帧只在下一帧选择时优先于普通业务帧。本节只记录 server 侧实现策略。

当前 server 侧实现为：

- client-facing 与 storer link 通过 `sessionio.Runtime` 使用 `PriorityWriter`；gateway -> storer route connection 的 RPC 与 notice writer 直接使用 `PriorityWriter`
- writer 维护 heartbeat、urgent、normal 队列；下一帧固定按 `heartbeat -> urgent -> normal` 选择，urgent 队列非空时永远优先于 normal，不设 burst 上限或让出配额
- 当前正在发送的 payload 不打断；选出完整 payload 后交给 `frame.WriteFrame`，`frame` 只写长度和 payload，不做优先级或业务判断
- 哪些控制帧进入 `urgent control` 由协议边定义，见 [client-gateway](../../protocols/network/client-gateway.md) 与 [gateway-storer](../../protocols/network/gateway-storer.md)
- 会话处理器产生的应答通过 `PriorityWriter.Take` 移交所有权，由 writer 按操作码和帧标志确定优先级

当前 server 侧数据面并发固定为：

- 每个连接固定 8 个 data worker（`dataWorkerCapacity`）
- data admission 队列容量为 64（`dataPipelineCapacity`）
- 同一 session 的读可以并行；写保持单飞，并等待该 session 已准入的读排空
- 心跳队列容量 8；认证与 Open 共用容量 16 的队列；Close 使用独立的容量 16 的队列；每条连接最多同时处理 16 个 Describe

异步 notice 的输出准入不等待物理 frame 完成：普通 data-changed notice 或 urgent close notice 在对应输出预算耗尽时立即结束目标连接。普通数据 response 和主动 RPC 仍可等待队列容量；任何 frame 一旦开始物理发送，都必须整帧发送完成。gateway-storer 接收方向把 storer notice 放入容量 `32` 的队列，由单个 worker 按序桥接到 client notice 通道；队列写满时结束该 route connection，按 route 失效清理。

client-facing 的 `SessionResume` 和 `CompactRenegotiate` 转发各有 `5s` 预算，超时后关闭该会话并发出 `SessionCloseNotice(ProtocolError)`；`SessionPause` 转发不设超时。

当前不做：

- heartbeat 合并、覆盖发送或单槽位去重
- 为极差网络单独保活

## 运行时结构

- `server` 的 writer、heartbeat 和 reconnect 更偏“常驻 worker + 每轮推进一个最小动作”。
- client 连接看门狗与 storer link 看门狗共用 `server/internal/heartbeat.Watchdog`，各自只保留超时常量和错误文案。
- `server/internal/frame` 只做帧定界：`ReadFrameInto` 读 4 字节长度和 payload，`WriteFrame` 写长度和 payload；不 import `proto`、`session` 或存储。
- `server/internal/sessionio.Runtime` 按收帧顺序判断读写准入，并将会话控制交给 `session_control.go`。每个会话最多同时执行一个 Pause、Resume 或重协商。传输会话的阶段是 `paused / active / pausing / resuming / renegotiating`，只有 `active` 准入读写；关闭直接摘除对象。
- `SessionDescribe` 使用目标会话的 context，不参与读写排空，也不占用认证或 Open 队列。Close 进入读循环即撤销会话，取消尚未完成的 Describe；已被 writer 选中的帧仍须发完。
- Close 的后端处理不等待先前的认证或 Open 返回。反方向保序：后到的 Open 必须等待先前的 Close 处理完成。本地是调用关闭逻辑，远端是将关闭通知交给 writer，均不表示旧 I/O 一定已退出。
- `server/internal/sessionio/frameclass.ClassifyFrame` 是业务连接的唯一 frame 分类入口；`ClientFacingProfile`、`StorerLinkProfile` 和 `GatewayStorerProfile` 只声明连接方向差异，统一完成 header、flags、opcode、request/session 标识和 request body 校验，并把已解析的 `Frame` 交给 lane。
- client connection、storer link 和 gateway-storer reader 共用 `frame.ReadFrameInto`、`sessionio/frameclass.ClassifyFrame`、`sessionio/writer.PriorityWriter` 和统一协议错误处理；client/whole 通过现有 Gateway client runtime 装配，gateway-storer 保留 pending response 与 notice queue 的业务职责。
- `server/internal/sessionio/writer.PriorityWriter` 是常驻单步 physical writer；每轮只取一个完整 payload，交给 `frame.WriteFrame` 写入 socket。normal、urgent、heartbeat 三个队列容量分别为 64、16、4；urgent 永远优先于 normal，没有 burst 上限。
- `server/internal/sessionio/capacity.Estimator` 由 runtime 持有，按连接采样带宽；sessionio 不把带宽状态复制到 transport。
- Open 成功后会话处于 Paused。读循环从收到 Pause 起拒绝新读写，直至 writer 开始发送成功的 ResumeAck。暂停前已准入的任务携带 `AdmittedBeforePause`，可继续访问存储。
- gateway 等待已准入的读写进入上游发送队列，再在同一 normal FIFO 发送 Pause。嵌入式路径以本地调用完成作为入队信号。上游接收循环按本跳未应答读写验证 PauseAck。
- gateway 和 storer 都在发送 PauseAck 前等待该会话的所有旧响应入队。PauseAck 走同一 normal FIFO，旧响应不会跨越版本切换。Pause 没有超时，关闭会取消会话上下文并唤醒排空等待者。
- 收到重复 Pause、重复 Resume 或提前的 PauseAck 时，按[会话状态机](../../protocols/network/README.md#会话状态机)关闭对应会话。
- server 的 data admission 是有界队列语义：`read_loop.go` 先占用准入槽，再把 data 帧交给 `data_scheduler.go`；scheduler 启动固定数量的 data worker。读之间可以并行；同一 session 的写保持单飞，并且要等该 session 已准入的读排空。8 个 worker 全部忙碌时，其他会话的数据请求也要等空位。64 个数据槽已占满时，第 65 个数据请求会阻塞读循环；Describe 槽耗尽后再收到 Describe 也会背压。此时后续心跳和 Close 尚未被读取，独立队列不能越过同一字节流中未处理的帧。容量与 worker 数见 [当前连接层发送优先级约定](#当前连接层发送优先级约定)。
- 单个会话取消时，worker 仍然报告任务完成并释放流水线名额。整个 runtime 停止时，scheduler 和 worker 一起退出。
- Open 成功后，Gateway 先登记客户端与上游会话映射，再把 Open 应答交给 writer。writer 选定应答时会再次确认会话仍属于当前连接。上游 writer 选中 Open 前取消，直接摘除 pending 项；选中后取消，接收循环对迟到的成功应答补发 Close；如果接收循环已交付映射，则由调用方回滚。三种情况互斥。
- route、授权和 session 映射均绑定连接或上游会话标识，旧连接的清理不会删除替代连接已经建立的状态。
- `sessionio` 的传输会话对象持有取消上下文、暂停状态以及 forward/reply 两个排空计数。关闭先从活动表摘除并取消 context，worker 仍负责释放已准入任务的流水线名额。通知映射在取消时一并摘除，不保留失效历史项。

### 心跳、重连与关闭原因

- client-facing：`ConnHeartbeat` 请求刷新该连接看门狗；连续 `10s` 未收到心跳关闭该 client 连接及其名下会话。client-facing 写超时同样为 `10s`。
- gateway 每 `5s` 向已注册的 storer route connection 发送 `LinkHeartbeat`，单次响应超时 `5s`；写错误、非 `OK` 状态或 nonce 不一致时关闭该 route connection。该 route connection 写超时为 `5s`。
- storer link 看门狗超时 `10s`，收到 `LinkHeartbeat` 时刷新；storer link 写超时同样为 `10s`。
- `role=storer` 的 `rw` 与可选 `ro` 导出各自维护一个 link worker。链路结束后等待 `5s` 重连并重新注册；拨号超时 `5s`，注册响应超时 `5s`。
- TLS 握手或 Hello 失败、注册被拒绝或注册响应超时按 bootstrap fatal 处理，终止整个 storer 进程；拨号失败和已建立链路断开按上述间隔重连。
- client 连接关闭时，按结束方式选择传给上游会话关闭通知的原因：正常结束时为 `NormalClose`，进程收到退出信号时为 `GatewayShutdown`，协议违规时为 `ProtocolError`。

### 暂停/恢复测试范围

- `sessionio/session_control_test.go` 在两种连接上验证暂停、重复控制及 Describe 取消，并覆盖 ResumeAck 发送边界、阻塞的 Open 与 Close 顺序。
- `gateway/integration_test.go` 对 whole 和独立 gateway 分别断言首次恢复前拒绝读写、协商、恢复、写入、暂停再恢复、读回内容及关闭后拒绝。
- `gateway/client/pause_drain_test.go` 与 `pause_production_test.go` 分别检查上行请求顺序和下行响应顺序。
- `gateway/storer/pause_order_test.go` 验证提前确认只影响匹配的上游会话。
- `storer/gateway/link` 的测试覆盖延迟写、版本提交和关闭中止排空。
- `storer/integration_test.go` 通过 whole 入口验证成功及错误读响应均先于 PauseAck。

## storage I/O 取消范围

server 的数据流水线通过 `context.Context` 取消未完成请求。`server/internal/storage.Store` 统一处理范围、零长度、只读、context、`ioGate` 协调与错误映射，底层只有三种实际访问来源：

- 有界内存区域（RAM 或 raw mmap）：读写填充是内存拷贝或填充；进入拷贝前检查 context，拷贝完成后返回。
- 普通文件 ByteIO（raw 禁用/不支持/失败映射回退）：在门控等待阶段响应取消；进入 `os.File` 系统调用后 Go 没有可移植的强制中断接口，连接关闭或 context 取消不能保证立即返回。
- 插件嵌入 ByteIO：在门控等待阶段响应取消；进入跨语言 `read_at` / `write_at` / `fill_range` / `flush` 回调后不可中断，提供端负责并发安全。

文件或插件 I/O 返回后，上层仍会检查 context 并丢弃已取消请求的 response。对 write 来说，如果写入已经提交完成，`writeCommittedHook` 仍然执行，不能把“response 被取消”解释成“磁盘写入未发生”。不给 `os.File` 或插件回调增加后台 goroutine 来伪造取消：不可中断的调用无法可靠取消，也无法判断写入是否已经提交。

连接运行时的取消语义固定为：停止排队、停止生成可回传的 response，并结束连接状态；storage 的提交语义由后端访问方式返回的实际 I/O 结果决定。会话 runtime 停止时会等待已启动的 worker 和在途回调退出，随后 `RoleRuntime` 才停止后台通知并释放后端。

统一门控使用事件驱动的等待，内存区域和两种 ByteIO 来源共用同一实现。读可以并发，写和 Close 互斥，等待写入的请求优先于后续读请求，等待中的 context 可以被取消。普通 `os.File` 或插件回调已经进入系统调用/回调后仍受其不可中断语义限制；Close 等待所有在途调用返回后才同步和解映射/关闭/卸载。

## route / connection / session 清理

当前 gateway 在 route 失效后按以下顺序清理本地状态：

1. 撤销该 route
2. 撤销该 route 名下未消费 `auth_id`
3. 按旧 route 的连接 ID 原子摘除对应会话映射
4. 对仍在线的 client 取消传输会话并发出 `SessionCloseNotice`

当前 gateway 在 client 连接失效后按以下顺序清理本地状态：

1. 断开该 client 连接
2. 撤销该连接的授权，按连接 ID 摘除会话映射
3. 取得映射移除权的一方负责关闭对应上游会话；本地调用存储会话关闭，远端发 `SessionCloseNotice`。若关闭通知无法入队，终止相应上游链路以回收会话。

当前 storer 在 connection 结束后：

- 关闭该 connection 名下本地 session
- 结束该连接的 link runtime
- `role=storer` 由对应 link worker 等待 `5s` 后重连并重新注册；`role=whole` 只关闭该 client 连接名下 session，不结束进程

清理产生的协议事实和 notice 语义见 [client-gateway](../../protocols/network/client-gateway.md) 与 [gateway-storer](../../protocols/network/gateway-storer.md)。

## 共享的数据面执行路径

Whole 的本地适配器和 Gateway + Storer 的远程链路都进入同一个 `SessionDataPlane.Execute`。读写时一次性取得会话、压缩版本和 I/O lease 的快照，后续读写、解码和提交都使用这份快照，避免一次请求在多个状态表之间观察到不同版本。远程链路只保留帧收发、注册、心跳和连接生命周期职责。

Compact 的支持版本由 `compact/go` 自身导出。Storer 保存会话的协商版本，Gateway 不保存副本，也不解析 `[network].compression_enabled` 或重写数据面 body。`[network].compression_enabled` 默认 `true`，作用于 `whole` 和 `role=storer`：开启时服务端能力集为 raw `0` 加 compact 支持版本；关闭时只提供 raw `0`。服务端按版本隔离上下文池；空数据与全同字节在检查开关和借用上下文前按固定编码处理，其他数据在开启时交给 `EncodeMixedAt`、关闭时使用 raw，静态表选码复用同一次特征采样。实验策略位于 `compact/go/internal/experiment`，编解码路径不依赖它。

## `whole` 的 client-facing 结果

`whole` 虽然内嵌 gateway，但对 client 暴露的仍是标准 client-gateway 协议，协议行为见 [client-gateway](../../protocols/network/client-gateway.md)。

因此：

- client 不需要知道对端是独立 gateway 还是 `whole`
- `whole` 对 client 的心跳超时与连接失效，只关闭该条连接和其名下 session，不结束整个进程
- storage I/O 失败通过 `SessionDataPlane` 映射为 `0x1301..0x1304` 的会话错误响应，不终止整个 `whole` 进程
- `whole` 内部 metadata 来源与 `data changed` 决策路径，与独立 storer 模式保持同一语义
