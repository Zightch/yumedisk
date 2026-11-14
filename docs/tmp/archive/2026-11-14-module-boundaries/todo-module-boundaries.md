# 模块职责边界整理 TODO

状态：已完成（2026-11-14），归档留作追溯。

执行结果：

- 服务端拆成 `internal/frame`（纯帧定界）和 `internal/sessionio`（连接级会话运行时：读循环、dispatch、outbound、dataplane、pause、版本、改写）。
- 客户端 `transport_client` 只保留 frame、socket/TLS readiness 和带宽采样；队列、pause、版本、改写移到 `gateway_connection/outbound`。
- `internal/session` 的 `Service` 移到 `internal/storer/session`；`cmd/gateway` 不再依赖 `internal/storage/file`。
- 带宽估计改为每条连接一个实例，`proto` 编码函数接收 `gbps`。
- 60 KiB、pause 超时、cache 默认值各保留一处定义。
- `NetworkMedia` 没有抽共享 crate：两份实现的宿主生命周期和诊断注册不同，保留为允许的重复，并在 `docs/public/network-media/structure.md` 写明同步要求。
- denseMem 直通写进 `project-scope`、`driver-app/architecture`、`component-map` 和 `runtime-structure`，作为唯一允许的驱动直读介质路径。

本轮把 transport 收回到“只做帧定界”，把会话状态、队列、pause、版本和压缩改写放回会话层；
同时处理审计中发现的依赖、状态作用域和单一定义问题。denseMem 直通保留，作为允许的例外写进文档。

## 1. 目标要求

- `transport` 只做帧定界：读 2 字节长度、读 payload、交给业务、立即下一轮读；写只写长度和
  payload。它不认识 `proto` header、opcode、session、request_id、压缩码、pause 和版本。
- 队列、优先级、pause、版本、压缩改写、request/response 配对、读写顺序属于连接/会话业务层。
- gateway 不依赖 storer 的文件后端；`go list -deps ./cmd/gateway` 不包含
  `internal/storage/file`。
- 带宽估计按连接持有；一个 gateway 上的多条链路互不影响压缩选码。
- 60 KiB 上限、pause drain 超时、cache 默认值各只有一个来源。
- denseMem 直通写成明确例外：只有 denseMem 的已锁定共享 section 由 SCSI 直接读写；
  文件盘、稀疏盘和网络盘仍走 AppKernel 数据面。

## 2. 当前现状

- `server/internal/transport` 同时负责帧定界、控制帧分类、请求配对、优先级队列、per-session
  pause、compact 版本、压缩读响应改写和读写顺序：
  - `runtime.go:134-180` 读一帧后直接调用 `ClassifyFrame` 并分发 lane；
  - `runtime.go:483-525` 按 opcode 串行读写；
  - `runtime.go:551-558` 从 `ReadAt` body 读 `rawLen`；
  - `priority_writer.go:249-300` 解码压缩响应、改写队列帧、维护 paused session。
- `windows/network-core/src/transport_client` 保存 `QueuedFrame { session_id, raw_len, version }`、
  `paused_sessions`，并调用 `rewrite_write_request_to_raw`。
- `internal/gateway/client/contracts.go` 和 `gateway/client/session/contracts.go` 为了
  `session.OpenResult` 导入 `internal/session`；该包的 `service.go` 导入 `internal/storage/file`。
- `internal/proto/bandwidth.go` 的 estimator 是进程全局；`transport/capacity.go` 为每条连接
  采样后写入同一个全局窗口。
- `session/metadata.go` 和 `proto/compression.go` 各定义一份 60 KiB；两个 handler 各定义一份
  4 秒 pause 超时；两个宿主的 `network_media.rs` 各定义一套 cache 默认值。
- `YumeDiskSCSI` 已有 denseMem 直通：`media/media.c` 锁定 App 共享 section，`scsi.c` 和
  `queue/write/write.c` 直接读写介质；职责文档没有记录这个例外。

## 3. 工作内容

按顺序执行，前一项通过测试后再做下一项。

1. **表征测试**：固定现有 pause/resume/renegotiate、队列优先级、request 配对、读写顺序和
   close 行为。
2. **服务端 frame 抽取**：把 `ReadFrameInto`、`WriteFrame`、长度常量移到 `internal/frame`，
   调用点改为 `frame`，行为不变。
3. **服务端分层**：`internal/transport` 拆成 `internal/connection`（读循环、写循环、连接统计）
   和会话业务（dispatcher、outbound、dataplane、pause、版本、改写）。`connection` 不 import
   `proto`、`session`、`storage`。
4. **客户端分层**：抽出 `network-core/src/frame.rs`；`io_driver` 只做 socket/TLS 和帧编解码；
   `GatewayConnection` 持有 heartbeat/urgent 队列和 request 配对；`DiskSession` 持有 pause、
   版本和 normal 队列。
5. **会话 contracts 拆分**：新增只含类型的 contracts 包，gateway 只依赖它；
   `SessionService` 移到 `internal/storer/session`。
6. **常量统一**：60 KiB、pause 超时各保留一处定义。
7. **带宽估计按连接**：estimator 从 `proto` 全局变量移到连接对象；编码入口显式接收 `gbps`。
8. **宿主默认值**：cache 默认值移进 `cache` crate；两份 `NetworkMedia` 先统一默认值，
   再评估是否抽共享 crate，不抽时在 `docs/public/network-media/structure.md` 写成允许的重复，
   并加行为一致性测试。
9. **文档**：更新 `transport.md`、`runtime-structure.md`、server/rust-cli/tauri 网络文档；
   在 overview、driver-app 协议和 runtime-structure 写清 denseMem 直通例外。
10. **总验证**：全量 Go/Rust 测试、`go test -race`、tauri 前端检查、vm_win11 端到端
    pause/renegotiate、双客户端带宽隔离、慢链路抓包。

## 4. 实现细节

**服务端目标结构**

```text
internal/frame/          # ReadFrameInto、WriteFrame、1..65536
internal/connection/     # read_loop、write_loop、metrics；只依赖 io/net/frame
internal/session/        # contracts、dispatcher、outbound、dataplane、manager
internal/storer/session/ # 文件后端的 SessionService
```

- `frame` 不 import `proto`、`session`、`net`，只接受 `io.Reader/io.Writer`。
- 读循环：`frame.Read` -> 复制一次 payload -> `dispatcher.Dispatch(payload)` -> 下一轮读。
  `Dispatch` 只入队并立即返回，解析在 session worker 上执行。
- 写循环：`outbound.NextFrame()` -> `frame.Write`。`connection` 不知道 paused、version、raw_len。
- `session/outbound.go` 持有 heartbeat、urgent 和每 session 的 normal 队列；paused session 的
  normal 队列返回空；重协商时 session 改写自己队列里的压缩帧。
- `session/dataplane.go` 持有 per-session 读写顺序；`connection` 只提供有界队列和 worker。
- `session/dispatch.go` 负责 `proto` header 解析、opcode/flags 校验、lane 路由、请求配对。

**客户端目标结构**

```text
network-core/src/frame.rs          # 2 字节长度编解码
network-core/src/transport/        # socket/TLS I/O owner，只搬运完整帧
network-core/src/gateway_connection.rs  # heartbeat/urgent 队列、request 配对
network-core/src/disk_session/     # pause gate、版本、normal 队列、改写
```

- `transport_client` 只保留 `send_frame(payload)`、启动/关闭、I/O owner 和统计。
- `DiskSession` 的 normal 队列在 pause 时不返回帧；重协商改写逻辑放在 `DiskSession`。
- 读方向：I/O owner 解码出一帧后调用 `GatewayConnection::dispatch`，该函数只入队并返回。

**依赖与常量**

- contracts 包只含 `Record`、`Metadata`、`OpenResult`、session 错误和 `MaxDataPlaneRawBytes`；
  `proto` 复用该常量，不再另定义。
- `PauseDrainTimeout` 放在 session 层，gateway 和 storer handler 共用。
- 带宽 estimator 每个连接一个实例；`proto` 的编码函数接收 `gbps`，不读全局状态。
- `cache` crate 导出 `NetworkDefaults` 和 `network_cache_config(temp_dir)`；两个宿主删除
  各自的 `CACHE_*` 常量。

**denseMem 例外约束**

- 只对 denseMem 的共享 section 生效，页面在创建盘时锁定；
- SCSI 不打开文件、不建网络连接、不持有介质配置；
- 直通关闭或非 denseMem 时仍走 AppKernel 数据面；
- AppKernel 仍是介质指针和租约的所有者。

## 5. 测试工作

- 单元测试：frame 的长度边界；connection 读循环不阻塞；outbound 的 pause/rewrite/优先级；
  session dataplane 的读写顺序；contracts 不影响 storage。
- 回归：`go test -race ./...`、`cargo test`（cache、compact、network-core、BackendRust、
  rust-cli、tauri-client、yddr）。
- 依赖检查：`go list -deps ./cmd/gateway` 不含 `internal/storage/file`；`internal/frame` 不含
  `proto`/`session`。
- 端到端：两个客户端共享一个 gateway，其中一个限速；确认两边压缩选码互不影响。
- pause/resume/renegotiate 在 rust-cli 和 tauri-client 各跑一遍；慢链路抓包确认队列帧变 raw、
  后续新帧用新版本。
- 文档检查：`docs/` 主线和 README 链接为 0 断链。

## 6. 开发原则

本轮遵循 [`docs/development/development-principles.md`](../../../development/development-principles.md)，
逐条写本轮的具体约束：

- **极简核心（第 1 条）**：先机械抽出 `frame`，再分连接层和会话层；每一步只做当前层需要的最小
  接口，不提前抽通用框架。
- **激进更新（第 2 条）**：迁移完成后直接删除旧的 transport 业务接口、writer 里的
  `raw_len/version`、`SetVersionLookup`、`SetSessionPaused`，不保留兼容桥和双轨队列。
- **单一来源（第 3 条）**：帧长度、60 KiB、pause 超时、cache 默认值各一处定义；pause 和版本
  只由 session 持有。
- **边界检查（第 4 条）**：帧长度校验只在 `frame.ReadFrameInto` / `WriteFrame` 做一次；
  proto header 和 body 校验只在 session dispatcher 做一次；下游按已成立的数据处理。
- **结构重构与层次依赖（第 5 条）**：依赖方向固定为
  `frame <- connection <- sessionio/session`；`frame` 不依赖业务，`connection` 不依赖
  `proto`/`session`，gateway 不依赖 storer 存储。目录按职责拆分，不保留 `xxx_a` 前缀平铺。
- **删除优先（第 6 条）**：旧 queue 里的业务字段、重复常量和兼容入口在替代实现通过测试后删除；
  不保留“以后可能用”的分支。
- **测试覆盖（第 7 条）**：每层补边界测试，重点覆盖 pause/renegotiate 的状态竞争、队列改写、
  读写顺序、连接关闭和长度边界；重构后删除验证旧结构的失效测试。
- **文档跟随实现（第 8 条）**：transport 边界、denseMem 例外、连接层和 session 层的职责在实现
  完成时同步改写文档主线，不留旧说法。
- **语言风格（第 9 条）**：沿用项目术语（slot、SRB、session、target、staging、`READ_BATCH`）；
  每条说明写清执行者、动作、对象和结果，不用禁止词表里的比喻词和空泛形容词。
- **本轮附加约束：先固定行为再改结构**。每个工作包开始前有当前行为测试，完成后跑同一组测试；
  没有测试证明行为不变，不继续下一包。
