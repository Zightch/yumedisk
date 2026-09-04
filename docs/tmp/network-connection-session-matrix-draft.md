# 网络连接与会话矩阵架构草案

## 1. 文档定位

本文档记录 `tauri-client` 网络连接、逻辑会话和网络盘操作的下一版目标架构草案，用于继续讨论和约束后续设计。

本文档不是 TODO，不表示其中结构已经实现。当前正式实现口径仍以 `docs/projects/tauri-client/network.md` 为准；只有草案经过确认并完成代码迁移后，才应更新正式文档并删除已经被替代的旧结构。

本草案重点解决以下问题：

- 连接生命周期与逻辑网盘会话生命周期相互包含，导致自动重连、添加、导入和重扫之间形成复杂冲突。
- 物理连接重建后，旧连接上的认证结果、`auth_id`、`session_id` 和数据请求状态全部失效，但逻辑会话仍需要保留。
- 重扫当前同时承担收集、连接、认证、开盘、裁决和提交，生命周期过长，且容易与其他操作争夺同一组状态。
- 后续如果增加新的连接管理方式，继续让 connection 直接包含多个 disk session 会使冲突关系持续扩张。

## 2. 核心结论

目标结构不再表达为“一个 connection 包含多个 disk session”，而是拆成独立状态机，并通过映射协调层接线：

```text
磁盘配置层
  -> 声明本地网络盘及其期望状态

会话层
  -> 持有逻辑会话、会话状态和待处理 I/O

映射协调层
  -> 持有稳定路由、临时 binding、任务依赖和状态消息

连接层
  -> 持有 endpoint、TCP/TLS、generation、心跳和重连策略
```

连接层和会话层之间存在两类关系：

```text
稳定关系：
LogicalSession -- DesiredRoute --> Endpoint

临时关系：
LogicalSession -- ActiveBinding --> Endpoint + ConnectionGeneration + wire_session_id
```

稳定关系描述“该逻辑会话希望连接哪个服务器”，不会因 TCP 断开而删除。临时关系描述“该逻辑会话当前绑定到哪一代物理连接上的哪个协议 session”，物理连接断开后立即失效。

这里的“矩阵”是稀疏接线关系，不是允许一个逻辑会话同时绑定多条连接。固定约束为：

- 一个逻辑会话只有一个 `DesiredRoute`。
- 一个逻辑会话最多只有一个有效 `ActiveBinding`。
- 多个逻辑会话可以指向同一个 endpoint。
- endpoint 可以不断产生新的 connection generation。
- connection generation 变化只替换临时 binding，不重建逻辑网盘对象。

## 3. 分层与状态所有权

### 3.1 磁盘配置层

磁盘配置层持有用户和产品配置事实：

- `local_disk_id`
- `disk_name`
- 规范化后的 `server_url`
- `remote_disk_id`
- `auth_material`
- 容量、只读属性等稳定预期
- 自动挂载、缓存和压缩配置
- 逻辑会话的期望状态

磁盘配置层不持有：

- `GatewayConnection`
- connection generation
- `auth_id`
- `wire_session_id`
- 连接 reader/writer
- 临时重连任务

### 3.2 连接层

连接层按规范化 endpoint 管理物理通信资源。第一版 endpoint key 仍可直接使用规范化 `server_url`；如果未来连接参数增加，则统一扩展 endpoint key，不能由上层自行拼接第二套键。

连接层负责：

- TCP connect
- TLS 和 Hello bootstrap
- 当前 connection generation
- 连接 reader、writer、heartbeat 和发送队列
- 自动重连与单次重连尝试
- 连接级故障分类
- 发布连接状态消息
- endpoint 没有任何需求后的空闲关闭策略

连接层不负责：

- 保存逻辑磁盘配置
- 保存所属 `DiskSession` 列表并逐个恢复
- 决定某块盘是否 invalid
- 执行磁盘目录的添加、删除或持久化
- 直接遍历会话并修改会话生命周期

### 3.3 会话层

会话层按逻辑会话 ID 管理长期存在的网络盘会话意图。逻辑会话不等于协议中的 `session_id`。

会话层负责：

- `DesiredState::Open/Closed`
- 认证材料和目标 `remote_disk_id`
- 稳定 metadata 预期
- 当前会话阶段
- 当前 binding 的可用视图
- 待处理业务 I/O 及其唤醒、取消和终态
- 会话级认证、协议和 metadata 故障结果

会话层不负责：

- 自己创建 TCP 连接
- 自己启动 endpoint 重连 worker
- 因单盘 close 直接关闭共享 connection
- 把旧 `auth_id` 或旧 `session_id` 带到新 generation

### 3.4 映射协调层

映射协调层是连接和会话之间唯一的接线与消息闸口，负责：

- `LogicalSession -> Endpoint` 的稳定正向索引
- `Endpoint -> LogicalSession[]` 的反向索引
- 每个逻辑会话当前的临时 binding
- 消费连接层状态消息
- 在连接可用后调度会话 attach
- 按 endpoint 把 `auth -> open -> describe` 送入 control lane
- 校验 generation、session revision 和 desired state
- 丢弃旧任务和迟到消息
- 将单盘结果发布给运行态与 UI

映射协调层不能复制连接层或会话层的最终状态。它只持有关系、任务和带版本的临时 binding。

## 4. 状态模型

### 4.1 连接状态

连接层建议使用以下状态：

```text
Offline
Connecting
Online(generation)
OneShotReconnecting(attempt_id)
AutoReconnecting(attempt, next_retry_at)
Closing
```

状态语义：

- `Offline`：没有可用物理连接，也没有正在执行的连接任务。
- `Connecting`：首次显式连接建立中。
- `OneShotReconnecting`：由重扫或其他显式操作触发，只执行一次连接尝试。
- `AutoReconnecting`：已有自动恢复需求，按有界退避持续尝试。
- `Online`：当前 generation 已经完成 TCP/TLS/Hello，可以承载控制和数据操作。
- `Closing`：应用退出或 endpoint 被明确关闭，不再接受新需求。

`OneShotReconnecting` 和 `AutoReconnecting` 的内部策略不同，但 UI 都显示“重连中”。如果单次尝试期间出现自动恢复需求，连接层将当前 endpoint 升级为 `AutoReconnecting` 并复用正在进行的尝试，不能再创建第二个连接 worker。

### 4.2 会话状态

会话层建议使用以下阶段：

```text
Detached
WaitingConnection
Authenticating(generation)
Opening(generation)
Describing(generation)
Ready(binding)
RetryWaiting
Closing
Terminal
```

会话还具有独立的期望状态：

```text
DesiredState::Open
DesiredState::Closed
```

固定判断为：

```text
DesiredState == Open
并且当前没有与 endpoint 最新 generation 匹配的有效 binding
=> 该会话需要 attach
```

“该会话以前已经登录过”只属于逻辑历史，不代表它在新连接上仍然登录。`auth_id`、认证 grant、`wire_session_id` 和 connection pending 都绑定物理 generation；generation 变化后必须重新执行 `auth -> open -> describe`。

## 5. 连接与会话消息机制

### 5.1 连接层输出消息

```text
ConnectionOnline {
  endpoint,
  generation,
  connection_handle
}

ConnectionOffline {
  endpoint,
  generation,
  attempt_id,
  reason
}

ConnectionRecovering {
  endpoint,
  attempt_id,
  mode
}

ConnectionClosing {
  endpoint
}
```

连接消息必须带 generation 或 attempt ID。旧 generation 的迟到 disconnect、reader 退出和 heartbeat 失败不能覆盖新 generation 的 `Online` 状态。

### 5.2 映射协调层输出消息

```text
SessionWaitingConnection {
  logical_session_id,
  endpoint
}

SessionBindingReady {
  logical_session_id,
  generation,
  wire_session_id,
  metadata
}

SessionBindingLost {
  logical_session_id,
  generation
}

SessionAttachRetryable {
  logical_session_id,
  generation,
  stage,
  reason
}

SessionTerminal {
  logical_session_id,
  reason
}
```

### 5.3 消息驱动规则

连接断开时：

1. 连接层发布 `ConnectionOffline(endpoint, generation, ...)`。
2. 映射协调层只解除指向该 generation 的 binding。
3. `DesiredState::Open` 的会话转为 `WaitingConnection`。
4. 逻辑磁盘、Backend target、`NetworkMedia` 和待处理 I/O 保留。
5. 自动重连策略由连接层独立推进。

连接上线时：

1. 连接层发布 `ConnectionOnline(endpoint, generation, ...)`。
2. 映射协调层通过反向索引找到该 endpoint 下所有 `DesiredState::Open` 的会话。
3. 已有当前 generation 有效 binding 的会话跳过。
4. `Closing/Terminal` 会话跳过。
5. 其余会话依次进入 `auth -> open -> describe`。
6. 每块盘完成后立即发布自己的结果，不等待同 endpoint 的全部会话结束。

新增会话意图时：

- endpoint 已经 `Online`：立即调度该会话 attach，不等待下一条 `ConnectionOnline`。
- endpoint 尚未在线：会话进入 `WaitingConnection`，不提前执行一个必然失败的 `auth/open`。
- endpoint 正在自动或单次重连：复用现有连接任务，不重复投递。

## 6. 会话 attach 与任务管理

会话层不会在连接不存在时提前执行 `auth/open`。映射协调层只在当前 endpoint 已发布有效 connection generation 后创建 attach 任务。

```text
ConnectionOnline(generation)
  -> select DesiredOpen sessions without current binding
  -> enqueue AttachSession(session_id, revision, generation)
  -> endpoint control lane
  -> auth
  -> open
  -> describe
  -> validate metadata
  -> publish ActiveBinding
```

任务至少携带：

- logical session ID
- session revision
- endpoint key
- connection generation
- attach stage

每个阶段执行前后都重新校验：

- 会话仍然存在；
- `DesiredState` 仍为 `Open`；
- revision 没有变化；
- endpoint 仍处于同一 generation；
- 当前尚未发布更新的 binding；
- 应用和会话没有进入 closing。

若任务迟到：

- 尚未产生 wire session 时直接丢弃。
- 已经 open 成功但提交 binding 前失效时，在对应 connection 上关闭这个临时 wire session。
- 不允许迟到结果复活已经删除或关闭的逻辑会话。

同一 endpoint 的 `auth/open` 仍进入现有 control lane，继续遵守协议互斥语义。不同 endpoint 可以并行；同一 endpoint 下每块盘独立完成并独立更新状态。

## 7. 重扫目标语义

### 7.1 重扫职责

重扫收缩为短生命周期触发器，只负责：

1. 根据持久化磁盘配置校准本地 `DesiredSession` 和稳定路由。
2. 收集需要显式尝试的离线 endpoint。
3. 为每个 endpoint 原子投递一次 `OneShotReconnect`。
4. 投递完成后立即结束本轮全局重扫。

重扫不再负责：

- 等待连接结果；
- 自己执行 auth/open/describe；
- 持有 fresh candidate；
- 等待同一服务器下全部磁盘完成；
- 在一个长生命周期 worker 中统一裁决所有结果；
- 直接替换 connection 或 session binding。

“重扫完成”只表示本轮本地收集和任务投递完成，不表示所有网络盘已经恢复。后续进度由 endpoint 和单盘状态持续表达。

### 7.2 连接收集规则

重扫按规范化 endpoint 去重，状态矩阵为：

| endpoint 当前状态 | 重扫行为 |
| --- | --- |
| `Online` | 跳过，不重复连接 |
| `AutoReconnecting` | 跳过，由自动重连继续推进 |
| `OneShotReconnecting` | 跳过或合并到现有 attempt |
| `Connecting` | 跳过或合并到现有 attempt |
| `Offline` | 原子切换为 `OneShotReconnecting` 并投递一次连接任务 |
| `Closing` | 跳过 |

收集与标记必须是一个原子入口，防止连续点击重扫为同一个 endpoint 建立多个单次任务。

### 7.3 本地会话校准前提

重扫虽然只向连接层投递 endpoint，但开始时仍需完成纯本地会话校准，保证所有应该恢复的网络盘已经存在稳定路由和 `DesiredState::Open`。

这一步不连接网络、不认证、不 open，也不创建临时 `DiskSession`。

该前提用于避免以下遗漏：

```text
endpoint 已经 Online
某块持久化磁盘的逻辑会话却不存在
重扫因 endpoint Online 而跳过
该磁盘也不会再收到新的 ConnectionOnline
```

映射协调层必须同时响应两类触发：

- 连接先上线，随后新增 `DesiredSession`；
- 会话先进入 `WaitingConnection`，随后收到 `ConnectionOnline`。

### 7.4 单次连接结果

单次连接成功：

- endpoint 转为 `Online(generation)`；
- 发布 `ConnectionOnline`；
- 映射协调层为所属等待会话执行 attach；
- 会话逐盘完成并逐盘刷新 UI。

单次连接失败：

- endpoint 回到 `Offline`；
- 保存本次 typed error；
- 取消该 endpoint 对应卡片的“重连中”；
- 不自动开始下一轮连接；
- 逻辑盘保持原有主状态，等待下一次用户重扫或其他显式需求。

## 8. UI 状态映射

磁盘卡片继续只有三个主状态：

- 已挂载
- 未挂载
- 无效

“重连中”仍然是附加状态，不成为第四种主状态。它由映射协调层提供的单盘派生结果统一计算：

```text
disk.reconnecting =
  session.phase in {
    WaitingConnection,
    Authenticating,
    Opening,
    Describing,
    RetryWaiting
  }
  or endpoint.phase in {
    OneShotReconnecting,
    AutoReconnecting
  }
```

如果 endpoint 正在连接，则所有通过稳定路由指向该 endpoint、并且仍希望打开的离线会话都可以显示“重连中”。

固定展示语义：

- 已挂载盘自动重连：保持“已挂载”，增加“重连中”。
- 未挂载盘等待恢复：保持“未挂载”，增加“重连中”。
- 无效盘被显式重扫：暂时保持“无效”，增加“重连中”。
- 单盘 attach 成功：去掉“重连中”，按配置保持未挂载或执行自动挂载。
- 单次连接失败或单盘 attach 失败：去掉“重连中”，保留原主状态并更新失败原因。

全局 `rescanLoading` 只覆盖本地校准、收集和投递。投递结束后立即结束 loading，不能继续用全局重扫状态锁住添加、导入和其他无关 endpoint。

## 9. 添加、导入、自动重连和重扫接线矩阵

### 9.1 endpoint 任务矩阵

| 操作 | `Offline` | `OneShotReconnecting` | `AutoReconnecting` | `Online` |
| --- | --- | --- | --- | --- |
| 重扫 | 投递单次尝试 | 合并/跳过 | 跳过 | 跳过 |
| 添加网络盘 | 投递或加入显式连接尝试 | 加入现有 attempt | 等待现有自动重连 | 直接进入会话 attach |
| 导入预览 | 投递或加入显式连接尝试 | 加入现有 attempt | 等待现有自动重连 | 直接进入预览 attach |
| 自动重连需求 | 启动自动重连 | 将当前任务升级为自动重连 | 合并 | 不操作 |
| 应用退出 | 进入 Closing | 取消并进入 Closing | 取消并进入 Closing | 关闭并进入 Closing |

### 9.2 同一逻辑盘冲突矩阵

逻辑网络盘唯一键继续使用：

```text
NetworkDiskKey(normalized_server_url, remote_disk_id)
```

| 并发场景 | 固定结果 |
| --- | --- |
| 自动重连 + 重扫 | 重扫跳过 endpoint 或合并任务，不创建第二个恢复者 |
| 自动重连 + 添加同一盘 | 最终唯一性闸口拒绝添加，不替换现有逻辑会话 |
| 自动重连 + 导入同一盘 | 确认闸口拒绝导入，清理预览临时 binding |
| 自动重连 + 添加另一块盘 | 共享 endpoint 状态；连接上线后另一块盘独立 attach |
| 添加 + 导入同一盘 | 最终提交只能成功一个 |
| 重扫 + 删除 | 删除提高 revision 并切换 DesiredClosed，迟到任务不得复活 |
| 重扫 + 编辑名称/自动挂载 | 不影响稳定路由；最新 revision 决定最终 UI 配置 |
| 连接恢复 + 单盘认证失败 | 只终止或标记该会话，不关闭其他盘的 endpoint |
| 旧 generation 迟到断线 | generation 不匹配，直接忽略 |

### 9.3 添加与导入的会话准备

添加和导入可以在 UI 层保留自己的准备态，但不能继续让 draft 或 preview 直接拥有并管理共享 connection。

预览需要认证和 `SessionDescribe` 时，使用带作用域和生命周期的临时会话意图：

```text
SessionScope::Draft
SessionScope::ImportPreview
SessionScope::FormalDisk
```

临时会话固定约束：

- 不进入正式磁盘配置；
- 不自动挂载；
- 默认不产生长期自动重连需求；
- 取消、超时或被覆盖后必须收束；
- 确认提交时重新执行唯一性和 revision 检查；
- 当前 generation 和 metadata 仍有效时可以原子提升为正式 binding；
- 无法安全提升时关闭临时 wire session，再按正式会话 attach 流程执行。

是否首版支持“预览 binding 原子提升”仍需在实现前确认。若该优化会扩大状态机，第一版可以明确关闭预览 wire session并走统一正式 attach，以换取更简单的唯一生命周期入口。

## 10. I/O 行为

连接状态变化只影响逻辑会话的可用 binding，不直接结束会话操作。

业务 I/O 到达时：

- `Ready(binding)` 且 generation 有效：进入当前 binding 的数据路径。
- `WaitingConnection/Authenticating/Opening/Describing/RetryWaiting`：留在会话层的 availability gate 或待处理队列。
- `Closing`：按主动关闭语义取消。
- `Terminal`：返回明确终态错误。

连接断开时：

- 未完成 I/O 不能继续使用旧 generation。
- 读取可以在新 binding 上重新执行。
- 固定 offset 覆盖写按当前已接受的恢复语义重新执行。
- 在协议没有幂等请求 ID 和服务端去重能力前，不能宣称跨连接通用 exactly-once。
- cache 接受写入只表示本地缓存成功，不能作为远端 I/O 已恢复的证据。

I/O 等待不能通过每个请求创建一个无界线程实现。具体采用 availability gate、请求句柄队列还是现有 Backend pending 机制，需要在实现设计中结合当前线程模型确定，但必须具备有界资源、关闭唤醒和终态释放能力。

## 11. 并发与迟到结果约束

### 11.1 版本字段

至少使用以下版本维度：

- connection generation：区分物理连接生命周期。
- connection attempt ID：区分单次或自动连接尝试。
- session revision：区分会话配置、删除和重新创建。
- logical session ID：区分本地逻辑会话身份。

### 11.2 必须拒绝的迟到结果

- generation 7 的 disconnect 不能清除 generation 8。
- revision 4 的 attach 成功不能提交到 revision 5 的会话。
- 已删除会话的 open 成功结果不能重新插入正式 session 表。
- 已取消预览的 describe 结果不能生成磁盘卡片。
- 单次重连 attempt 3 的失败不能把 attempt 4 已经建立的连接改回 Offline。
- 旧 binding 的 session notice 和 response 不能作用于新 binding。

### 11.3 任务合并键

连接任务按 endpoint 合并：

```text
EnsureConnection(endpoint)
```

会话 attach 任务按逻辑会话和 revision 合并：

```text
AttachSession(logical_session_id, revision)
```

同一任务键在 Connecting、Waiting 或 Running 时不能重复创建 worker。新需求只更新策略或加入观察者。

## 12. 故障归属

连接级可恢复故障包括：

- TCP 断开；
- TLS I/O 中断；
- heartbeat 超时；
- connect 暂时失败；
- 当前物理 connection 无法继续通信。

这些故障只改变 endpoint 和 binding，不直接使逻辑磁盘 invalid。

会话级终态故障包括：

- 认证材料无效；
- `remote_disk_id` 不匹配；
- metadata 容量或只读属性不符合稳定预期；
- 明确的 session 协议错误；
- 服务端明确拒绝且不属于可恢复窗口的 open。

这些故障只收束对应逻辑会话，不能关闭同 endpoint 下其他盘使用的连接。

协议帧损坏等连接级不可恢复错误可以终止当前 generation。它会使相关 binding 失效，但每个逻辑会话后续是等待新连接还是进入终态，仍由 typed error 和恢复策略统一决定，不能由 UI 或重扫通过字符串猜测。

## 13. 服务端边界

本草案第一阶段不要求修改服务器或协议。

现有服务端已经允许客户端在新物理连接上重新执行：

```text
AuthStart
-> AuthFinish
-> SessionOpen
-> SessionDescribe
```

客户端不得尝试复用旧连接上的 `auth_id`、challenge、grant 或 `session_id`。服务端继续把每条连接和每个 wire session 视为独立生命周期。

只有未来明确需要以下能力时，才重新评估服务端和协议：

- 恢复原 wire session，而不是重新 open；
- 跨连接 exactly-once 写入；
- session resume token；
- 服务端持久化幂等请求 ID；
- 一个逻辑会话同时跨多条连接并行传输。

这些能力当前都不进入本草案最小闭环。

## 14. 与当前实现的主要差异

当前实现中的以下关系需要在后续设计确认后被替换，而不是长期增加兼容桥：

- `GatewayRuntime` 内部注册多个 reconnect session，并由连接 runtime 主动遍历恢复。
- `ReconnectSession` 直接持有 `GatewayRuntime`。
- `NetworkCreateDraft` 直接持有 `Arc<GatewayConnection>`。
- draft 和 browser import preview 直接持有临时 `DiskSession`。
- 重扫自行执行 `acquire -> auth -> open -> describe -> candidate -> commit`。
- session close 直接参与共享 connection 的释放判断。
- UI 的 `reconnecting` 主要从当前 `DiskSession` 读取，无法覆盖“尚未建立 session、但 endpoint 正在单次重连”的状态。

目标结构收束后：

- connection runtime 只管理 endpoint 和 generation；
- logical session 只管理会话和 I/O；
- binding coordinator 只管理关系、消息和 attach；
- 添加、导入和重扫只提交配置或连接意图；
- 单盘 close 只撤销自身 desired route，通过消息释放 endpoint demand；
- connection manager 根据剩余 demand 统一决定是否空闲关闭；
- UI 读取单盘统一快照，不再从多个对象拼接推断状态。

## 15. 开发原则约束

本草案遵循 `docs/development/development-principles.md`：

- 极简核心：第一版只实现单 endpoint 当前 generation、单会话单 binding、连接消息触发 attach，不提前实现多连接并行和 session resume。
- 激进更新：新边界成立后直接删除旧的 session-contained-by-runtime 和重扫 candidate 双轨，不保留长期兼容桥。
- 单一真实来源：连接状态归连接层，会话状态归会话层，关系和 binding 归映射协调层，磁盘配置归磁盘配置层。
- 边界闸口：endpoint 任务合并、网络盘唯一性、binding 发布和 typed error 分类分别只有一个入口。
- 结构重构：按连接、会话、binding、任务和消息形成多层组件，不把所有逻辑再次集中到单个大型 manager。
- 删除优先：迁移完成后删除旧 connection/session 相互包含关系、旧重扫四段 candidate 流水和重复状态字段。
- 测试覆盖：重点覆盖 generation 迟到消息、revision 变化、任务合并、单次与自动重连升级、同 endpoint 多盘和关闭竞态。
- 文档跟随：实现完成后更新正式 Tauri 网络文档，并删除本草案或将其收束为正式架构说明，不能让两套口径长期并存。

## 16. 尚待确认的设计点

以下内容暂不在草案中伪装成既定结论：

- import preview 已打开的临时 wire session是否允许原子提升为正式 binding，还是确认后统一重新 attach。
- endpoint 在没有正式会话、只有 draft/preview 等短期观察者时的空闲关闭时限。
- 单次连接成功但某个会话 `SessionOpen` 暂时被拒绝时，是单盘立即失败，还是允许一个很短的有界 session retry 窗口。
- 全部正式网络盘是否从首次启动恢复开始就持续自动重连，还是只有曾经成功建立过 binding 的会话才进入持续自动重连。
- 重连期间应用退出的目标耗时和验收上限。
- 等待 I/O 的具体承载方式与资源上限。

这些问题应在进入 TODO 和实现阶段前逐项确定，避免实现过程中再次形成隐式分支。
