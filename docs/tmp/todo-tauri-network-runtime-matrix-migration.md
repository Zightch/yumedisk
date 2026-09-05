# Tauri 网络运行时矩阵迁移 TODO

本文件是当前 Tauri 网络盘重构的活跃待办。已完成事实以
[`docs/progress/README.md`](../progress/README.md) 为入口归档；旧的
`todo-tauri-auto-reconnect.md` 只反映上一代 Tauri 自管连接池方案，不作为本轮实现依据。

## 1. 目标要求

### 1.1 统一运行时模型

- `tauri-client` 必须与已经通过实机验证的 `rust-cli` 共用
  `network_core::client::NetworkRuntime`，由 network-core 统一持有 endpoint、物理连接
  generation、逻辑 session、wire session binding 和连接/session 矩阵关系。
- Tauri 不再自行实现 `ConnectionPool`，不再直接组合
  `GatewayConnection + GatewayRuntime + DiskSession`，也不再自行编排重连时的
  `connect -> auth -> open -> describe`。
- 正式加入 Tauri 运行态的所有网络盘固定使用 `ReconnectPolicy::Auto`，不增加磁盘级自动重连配置，
  不保留旧模型与新模型双轨运行。
- 同一规范化 `server_url` 下的多个逻辑盘复用同一个 endpoint 连接生命周期；不同 endpoint
  的连接、故障和恢复必须互相隔离。
- 逻辑盘绑定的是 logical session，而不是某一代 `GatewayConnection` 或某个可被服务端重用的
  wire session ID。旧 generation 的迟到断线、notice 和业务结果不得覆盖新 generation。

### 1.2 保持挂载并恢复 I/O

- TCP 或可恢复通信故障发生时，保留 Tauri 进程、磁盘配置、`NetworkMedia`、Backend target、
  Windows 磁盘、卷和盘符，不把磁盘主状态改成“无效”。
- 断线前尚未完成以及断线后新到达的读写都在 network-core availability gate 等待；不取消、
  不向 Backend 返回普通网络失败，也不绕过 logical session 使用旧连接。
- 服务恢复后由 network-core 重新连接并为每个 logical session 执行 `auth -> open -> describe`；
  metadata 一致时原 I/O 继续完成，最终文件必须通过大小与 SHA-256 校验。
- 主动拔出、删除、应用退出和不可恢复的认证/协议/metadata 错误仍是终态；终态必须唤醒等待 I/O、
  清理 target/session，并保证后续连接恢复不会复活已经关闭的磁盘。

### 1.3 收束四类操作冲突

- 网络盘添加、网络盘导入、运行态重扫和自动重连必须共享同一个 endpoint/session 真状态，
  不能各自创建连接池、复制 online/reconnecting 状态或并行决定同一盘的生命周期。
- 重扫只收集当前离线且没有自动重连推进中的 endpoint，向连接层发起一次性连接尝试后即可完成；
  已在线和自动重连中的 endpoint 必须跳过，不能打断或重启已有重连。
- 一次性重扫尝试与自动重连在 UI 上统一显示为“重连中”，但推进策略归 network-core，前端不得
  通过 badge 反推业务动作。
- 添加或导入与现有盘、草稿、重扫、自动重连同时作用于同一 `server_url/remote_disk_id` 时，
  必须在唯一边界闸口得到确定结果：复用、跳过或明确冲突；不得产生重复配置、重复 logical
  session、重复 Backend target 或第二条物理连接。
- 不同 endpoint 或不同 remote disk 的合法并行动作应正常推进，不能因为全局粗锁互相阻塞。

### 1.4 UI 状态要求

- 磁盘主状态仍只保留“已挂载”“未挂载”“无效”三种；“重连中”只作为卡片右上角辅助状态，
  不写入持久化配置，不成为第四种主状态。
- 已挂载盘断线期间继续显示“已挂载 + 重连中”；未挂载但 logical session 仍存活的盘显示
  “未挂载 + 重连中”；只有终态才显示“无效”。
- 重连完成、重连取消或进入终态后 badge 必须及时消失。UI 只消费 Rust 后端快照，不维护第二份
  reconnecting 真状态。
- 自动测试完成后必须提供一份人工测试矩阵，供用户重点验证导入、重扫、重连、添加四者的冲突、
  去重、状态展示和错误反馈。

## 2. 当前现状

### 2.1 已具备的 network-core 基线

- network-core 已提供统一 `NetworkRuntime`、`NetworkSessionRequest`、`OpenedNetworkSession`、
  endpoint generation 和 matrix runtime。
- rust-cli 已迁移到该入口，并在 PVE 本地 whole 与 Linux 公网 whole 上验证断线保留、自动重连、
  恢复后读写和哈希一致；该实现是 Tauri 本轮迁移的核心基线。
- network-core 已具备可恢复断线时的 logical session 保留、自动重新认证开盘、metadata 校验、
  blocked I/O 唤醒、主动 close 和 terminal 收束能力。

### 2.2 Tauri 仍存在的旧模型

- `state/network_client/connection_pool.rs` 仍按 `server_url` 自行维护 Empty/Connecting/Ready，
  持有 `GatewayConnection` 和 `GatewayRuntime`，与 `NetworkRuntime` 的 endpoint 所有权重复。
- `NetworkClientState` 同时持有旧 connection pool、opened session、网络盘创建草稿和待处理事件，
  shutdown 还需要分别关闭 draft connection、runtime 和 physical connection。
- 正式开盘、创建草稿、导入/启动恢复和重扫路径中仍存在直接 auth/open/describe 或根据当前
  physical connection 做决定的代码，尚未全部切换到统一 session request。
- opened session 表仍以 `server_url + remote_disk_id` 查找 `DiskSession`，并通过当前 wire
  `session_id` 反查 notice；需要改为以 logical session/matrix 绑定为稳定身份，并把 wire ID
  只留在 generation 内部。

### 2.3 已有但需重新接线的产品能力

- 后端 DTO 和前端卡片已经有 `reconnecting` 展示字段，可以保留展示协议，但其真值必须改为读取
  统一 runtime/session 快照。
- 当前已有网络盘创建草稿、浏览器协议导入确认、自动挂载、运行态重扫、拔出、删除、更新和进程
  shutdown 流程；本轮必须逐入口迁移，不能只修改自动挂载 happy path。
- 旧 `todo-tauri-auto-reconnect.md` 中的实机结论属于旧连接池版本，不能证明本轮统一矩阵迁移完成；
  本轮必须重新执行构建、自动测试和 PVE 断线续写验收。

## 3. 工作内容

### 3.1 盘点入口与确定唯一状态归属

- 逐项列出创建草稿、草稿加盘/删盘/提交/取消、协议导入确认、应用启动恢复、自动挂载、手动挂载、
  重扫、拔出、删除、更新、network notice、media invalidation 和 shutdown 的调用链。
- 明确唯一归属：endpoint/connection/generation/matrix/logical session 归 `NetworkRuntime`；
  Tauri 只持有本地配置与 Backend 绑定所需的 opened-session 句柄、草稿和待提交 UI 工作流状态。
- 明确正式盘唯一键和重复闸口，至少覆盖 `local_disk_id`、规范化 `server_url + remote_disk_id`、
  logical session ID 和 Backend target ID，禁止多处各自做不一致去重。

### 3.2 重建 Tauri 网络客户端状态

- 将 `NetworkClientState` 的 connection pool 替换为唯一 `NetworkRuntime`，删除
  `connection_pool.rs` 及其 Wait/Connect/Ready 状态机。
- opened session 记录改为保存 network-core 返回的 logical session 结果和稳定业务 metadata，
  不保存独立 physical runtime 所有权。
- 网络事件关联必须适应 connection generation 变化；禁止把可重用 wire session ID 当作跨重连
  全局身份。若上层无需处理 network-core 已收束的 transport 事件，应删除对应重复事件分支。
- shutdown 固定先关闭所有草稿/正式 logical session，再关闭统一 `NetworkRuntime`，最后由现有
  Tauri/Backend 生命周期收束 target 和缓存；任何等待 worker 都必须有确定唤醒和退出路径。

### 3.3 迁移创建、导入和挂载入口

- 网络盘草稿连接测试和加盘改走 `NetworkRuntime` 的统一 endpoint/session 入口；草稿取消必须关闭
  临时 logical session，提交时不得通过重新手写 auth/open 复制另一条 session 生命周期。
- 正式盘创建后固定使用 `ReconnectPolicy::Auto`；草稿到正式盘的所有权转移必须原子化，失败时
  回滚配置、session 和 Backend target，不留下半提交对象。
- 协议导入沿用现有预览和确认 UI，但确认入口必须经过同一重复闸口；导入已存在或正在添加的同一盘
  时返回稳定可理解的冲突，不覆盖当前挂载/重连状态。
- 应用启动恢复、自动挂载和手动挂载统一调用同一个正式盘 open/bind 流程，不再各自取得物理连接。

### 3.4 重写重扫语义

- 重扫在短锁内收集 endpoint 快照后释放锁，再执行外部连接动作；不在共享状态锁内做网络 I/O、
  Backend 调用或等待重连完成。
- 收集时跳过 online 和 auto-reconnecting endpoint，只为 offline endpoint 提交一次性连接尝试；
  相同 endpoint 的多个盘合并为一个连接任务。
- 重扫命令在任务成功提交/跳过后即可完成，不等待所有 session auth/open，也不替换仍存活的
  opened session；后续 connection online 由统一 runtime 通知相关 session 继续推进。
- 重扫进度 DTO 只表达本轮收集和提交结果；磁盘最终状态继续来自 runtime/session 快照，禁止用
  rescan running 字段复制连接真状态。

### 3.5 接通状态快照与终态清理

- `query_runtime_disks` 等后端映射直接从统一 logical session 读取 reconnecting/terminal/ready，
  保持现有三态主状态和卡片 badge 布局。
- 可恢复断线只更新辅助状态并保留 Backend target；终态错误进入唯一 cleanup/reconcile 闸口，
  防止 connection lost、session terminal 和 media invalidation 重复清理同一盘。
- 主动拔出、删除和应用退出先标记 desired closed/cancel，再关闭 logical session 与清理 target；
  验证旧 generation 的迟到事件不能让磁盘变回重连中或重新挂载。

### 3.6 自动化测试

- 为 `NetworkClientState` 补充统一 runtime 所有权、同 endpoint 复用、不同 endpoint 隔离、草稿取消、
  shutdown 和重复盘闸口测试，并删除只验证旧 connection pool 的测试。
- 为添加/导入/重扫/自动重连补并发窗口测试，至少覆盖：同 endpoint 合并连接、同盘重复拒绝、重扫
  跳过 online、重扫跳过 auto-reconnecting、添加复用 recovering endpoint、导入不覆盖已挂载盘、
  主动删除不被迟到恢复复活。
- 保留并更新可恢复/终态分流、metadata mismatch、缓存与直通 `NetworkMedia`、Backend target 清理、
  UI `reconnecting` 映射测试。
- 运行 network-core 全量测试、Tauri Rust 全量测试、`cargo fmt --check`、前端类型检查和 Tauri
  release 构建；检查 `git diff --check` 和构建产物来源。

### 3.7 PVE 自动实机验收

- 严格按 `docs/development/joint-debugging-environment.md` 使用恢复后的正式 PVE Win10，不使用
  2080Ti 临时主机；本地 server 验证也在 PVE 上完成。
- 构建 Tauri release 后记录 commit、文件大小和 SHA-256，通过规定 HTTP 分发，PVE 下载后再次
  校验，避免运行旧产物。
- 直接修改并复核 PVE 用户家目录 `.yumedisk/config.json`，让 Tauri 启动后自动挂载测试盘；
  测试期间只需启动/终止 Tauri，不依赖 UI 操作。
- 使用无缓存正式网络盘开始大文件写入，在写入尚未完成时停止 PVE 本地 whole，确认 Tauri、target、
  Windows 盘符和写入进程保留且 I/O 等待；恢复 whole 后确认原写入继续完成。
- 回读目标文件，校验源/目标大小和 SHA-256 完全一致；再做一次恢复后的新读写，排除仅挂载表面恢复。
- 至少补一轮同 endpoint 双盘或不同 endpoint 隔离检查，并验证重连期间终止 Tauri 能有界退出。
- 测试完成后清理测试进程和临时端口，不误杀 MCP runner、HTTP 分发服务或非本轮进程；结果归档到
  当天 `docs/progress/YYYY-MM-DD.md`。

### 3.8 人工冲突测试矩阵交付

- 自动验收完成后输出可直接执行的人工矩阵，横纵轴覆盖“添加、导入、重扫、自动重连”，并分别
  标明同 endpoint 同盘、同 endpoint 不同盘、不同 endpoint 三类输入关系。
- 每个用例必须给出前置状态、操作顺序/并发窗口、预期 UI、预期连接/session/target 数量、成功或
  冲突结果，以及操作后应核对的配置和盘符状态。
- 人工矩阵至少包含：自动重连中点击重扫、自动重连中添加同服务端新盘、自动重连中导入同盘、
  重扫期间添加、重扫期间导入、添加与导入同盘竞争、两个导入重复、两个添加草稿竞争、不同
  endpoint 并行，以及失败后再次操作可恢复。
- 人工测试由用户执行；本轮代码完成不能以人工矩阵尚未执行为由跳过自动化和 PVE 自动验收。

## 4. 开发原则约束

本轮严格遵循 `docs/development/development-principles.md`、
`docs/development/runtime-structure.md`、`docs/development/workflow.md` 和
`windows/tauri-client/AGENTS.md`。

### 4.1 极简核心与激进更新

- 只保留 `NetworkRuntime` 一套 endpoint/session 生命周期；删除旧 `ConnectionPool`、旧物理连接
  获取入口和被替代测试，不增加兼容桥或隐藏双轨。
- 不修改协议 wire format和服务端，不为本轮引入新的用户配置、第四种磁盘主状态或前端状态机。
- 优先复用 network-core、现有 Backend、现有 Tauri DTO 和 Element UI，不复制底层能力。

### 4.2 单一真实来源与边界闸口

- endpoint/generation/logical session/binding/reconnecting/terminal 的最终真状态只在 network-core。
- 配置唯一性、草稿提交和 Backend target 绑定分别设唯一决策点；UI、重扫和事件 reconcile 只消费
  结果，不维护镜像状态。
- 输入校验、规范化 URL、重复盘判断和冲突返回集中在业务入口，不把相同条件散落到命令、workflow、
  state 和前端多处兜底。

### 4.3 结构与运行时

- Tauri Rust 侧按 state、network runtime flow、workflow、command 和 mapper 分层；网络协议及连接
  恢复下沉 network-core，command 保持薄桥接。
- 共享锁内只做有界状态读取、快照或提交，不执行 connect/auth/open、Backend I/O、事件回调或条件
  等待。批量收集与单次提交在命名和调用层明确区分。
- 常驻 worker、重试和 shutdown 必须有唯一推进者、明确停止条件和确定资源释放；不允许由重扫、
  UI 和自动重连多个循环共同推进同一 endpoint。

### 4.4 删除、测试与文档

- 发现旧状态、旧事件或旧 helper 已被统一 runtime 覆盖时优先删除，不能保留“以后可能有用”的
  物理连接旁路。
- 并发、故障恢复、迟到事件、重复输入、资源释放和文件完整性是本轮测试重点，不以 happy path
  编译通过代替行为验收。
- 每个稳定子步骤完成后同步 progress、检查忽略项和提交；正式结构或运行时口径变化时同步正式文档。
- 当前 TODO 只保留未完成工作；本轮全部完成后将验收事实归档，不把历史过程继续留在活跃待办中。
