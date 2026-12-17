# 数据面

## 定位

本文档只定义会话打开后的 metadata 查询与共享数据面，不定义 client 盘对象或 server 内部转发表。

本文档的范围：

- 只讨论业务层的 `SessionDescribe / ReadAt / WriteAt / Notice` 语义
- transport 分帧、实际帧长和连接级收发规则不在这里重复定义

## 进入数据面的前置条件

client 进入数据面前必须已经完成：

1. client-gateway bootstrap
2. `AuthStart / AuthFinish`
3. 得到有效 `auth_id`
4. `SessionOpen(auth_id)` 成功并得到有效 `session_id`，session 处于 Paused
5. `CompactRenegotiate` 选定 compact 版本
6. `SessionResume` 成功
7. `SessionDescribe(session_id)` 获取 metadata

固定事实：

- 认证成功不等于可直接读写
- `auth_id` 不等于 `session_id`
- `SessionOpen` 是进入数据面的唯一入口
- `SessionOpen` 成功后 session 不能直接读写，必须先 `SessionResume`
- metadata 不从 `SessionOpen` 直接取得

## 共享数据面复用模型

`SessionDescribe / ReadAt / WriteAt` 的 body 与业务 `status_code` 语义，固定作为一套共享数据面定义复用。

这意味着：

- `client-gateway`
- `gateway-storer`

两条边上的这三类 op 使用同一份业务 body 模型。

若某条链路存在中间层，例如 gateway，则固定约定为：

- 中间层可以改写 `request_id`
- 中间层可以改写 `session_id`
- 中间层可以做 session ownership 与路由校验
- 中间层不生成第二套共享数据面 body 形状
- 中间层不重新定义第二套共享数据面 `status_code` 语义

## 读写排空顺序

以下规则对两跳分别生效，范围限定为本跳同一 connection 上的同一 session。排空只涉及 `ReadAt / WriteAt`，不计入 `SessionDescribe`、心跳和单向 notice。大块 I/O 按实际发出的每个分片分别配对。

1. 请求方开始暂停时停止接纳新读写。已经准入、仍需发送的请求必须先于 `SessionPause` 发出。请求方可以发完这些请求就发送 Pause，无须先等响应。
2. 响应方以本跳帧的接收顺序判断准入。Pause 前收到的读写即使尚未开始执行，也必须继续处理并回复，不得因暂停而返回 `0x1204`。从收到 Pause 起到成功恢复前，新到的读写一律以 `0x1204` 拒绝，不得延后执行。首次打开后尚未恢复时同样适用。
3. 响应方必须在 PauseAck 前发完全部旧读写响应，包括错误响应。旧响应之间可以乱序。不得将旧响应扣留到 Resume 后，也不得用任务完成或响应入队代替线上顺序保证。
4. 请求方按接收顺序检查 PauseAck。每个旧请求都必须已收到与本跳 `request_id`、`session_id` 和操作码匹配的完整响应。明确的 I/O 错误响应也计入。仅有本地超时、取消等待或放弃接收不能视为收到响应。
5. 若仍缺任何旧响应就收到 PauseAck，或在 PauseAck 后收到旧读写响应，立即判定该 session 损坏。使用 [SessionCloseNotice](#sessionclosenotice) 的 `protocol error (6)` 关闭该 session，终止其等待。不得暂存提前的确认等待补齐，不得因此关闭共享连接或其他 session。
6. 如果线上顺序正确，但本地仍在校验响应、解码读数据或处理错误，请求方继续使用原版本完成结算。这不属于提前确认。只有收到有效 PauseAck 且结算完成，才能在该会话上重新协商或恢复。已失效会话按关闭规则处理。

协议不规定读写或排空的完成期限。等待期间仍须处理关闭、连接失效和其他会话的消息。控制操作的时限见[控制事务](README.md#控制事务)。

## 压缩码

共享数据面里的压缩选择固定使用 `compress:u8`。

当前定义如下：

| 码值 | 含义 | 允许的 compact 版本 |
| --- | --- | --- |
| `0` | `raw` | 0 / 1 / 2 / 3 |
| `1` | `zstd-1` | 1 / 2 / 3 |
| `2` | `zstd-3` | 1 / 2 / 3 |
| `3` | `zstd-high`（level 10） | 2 / 3 |
| `4` | `chunked-flate` | 未启用；所有版本的解码器都拒绝 |
| `5` | `delta-u32 + zstd-1` | 2 / 3 |
| `6` | `shuffle16 + zstd-1` | 2 / 3 |
| `255` | `solid-byte block` | 0 / 1 / 2 / 3 |

补充说明：

- 版本 `0` 由端点自己处理，`ReadAt` / `WriteAt` 的 `compress` 只能是 `0` 或 `255`
- 版本 `1` 只接受 `0 / 1 / 2 / 255`；版本 `2` / `3` 接受 `0 / 1 / 2 / 3 / 5 / 6 / 255`；所有版本都拒绝 `4`
- `5` 解码时先解 zstd，再按小端 `u32` 做前缀和还原；`6` 解码时先解 zstd，再按低字节平面和高字节平面交错还原
- `compress=255` 时，`payload` 固定长度为 `1`
- `compress=255` 时，`payload[0]` 表示“当前块所有字节都等于这个值”
- `compress=255` 的解码结果长度由 `length` 决定
- 协议层只定义码表与 wire 形状，不定义发送端何时选择哪种压缩码

## Raw Data

本文中的 `raw 数据` 固定指一次 `ReadAt / WriteAt` 真正读写的逻辑数据 payload。

固定约定：

- 它只包含这次 I/O 的实际数据字节串
- 它不包含通用业务头
- 它不包含 `ReadAt / WriteAt` 的固定 body 头，如 `offset / length / compress`
- 对发送端来说，看编码前的输入数据
- 对接收端来说，看解码后的输出数据
- 单个 `ReadAt / WriteAt` 的 raw 数据最大长度固定为 `64KiB`

进一步约束：

- `ReadAt.length` 表示本次希望读取的 raw 数据长度
- `WriteAt.length` 表示本次希望写入的 raw 数据长度
- `payload` 字段只承载这段 raw 数据的编码结果
- 发送端完成压缩判优后，最终放进 `payload` 的字节串无论是 raw 还是压缩结果，都必须 `<= 64KiB`

## SessionDescribe

`SessionDescribe` 返回当前 session 绑定 metadata。

当前最小 metadata 集固定为：

- `disk_size_bytes`
- `read_only`
- `backend_id`

它描述的是这个 session 的可见视图，不保证动态 metadata 刷新模型。

其中 `backend_id` 的固定语义为：

- 标识当前 session 看到的 backend 身份
- 只用于等值比较
- 不保证跨 storer 重启后保持不变

补充说明：

- `SessionDescribe` 的成功响应 body 在复用该共享数据面的协议边之间保持一致

## ReadAt

### 请求 body

固定长度 `12` 字节：

| 偏移 | 长度 | 字段 | 类型 |
| --- | --- | --- | --- |
| `0` | 8 | `offset` | `u64` |
| `8` | 4 | `length` | `u32` |

### 成功响应 body

| 偏移 | 长度 | 字段 | 类型 |
| --- | --- | --- | --- |
| `0` | 1 | `compress` | `u8` |
| `1` | `N` | `payload` | `bytes[N]` |

约束：

- 请求里的 `length` 表示本次希望读取的 raw 数据长度
- 这个 `raw` 只包含实际数据字节串，不包含通用业务头，也不包含 `ReadAt` 固定 body 头
- `length` 必须在 `1..64KiB`
- `payload` 字段承载对应 raw 数据的编码结果
- `compress=0` 时，`payload` 就是原始数据，且 `N == length`
- `compress=1/2/3/5/6` 时，`payload` 是对应压缩码的结果，且 `N <= 64KiB`
- `compress=255` 时，`payload` 必须正好是 `1` 字节，且解码结果为重复该字节值的整块数据
- 无论哪种形态，接收端解码后的长度都必须等于请求里的 `length`

补充说明：

- 若这条数据面经过中间层桥接，`ReadAt` 的成功响应 body 语义保持不变

## WriteAt

### 请求 body

| 偏移 | 长度 | 字段 | 类型 |
| --- | --- | --- | --- |
| `0` | 8 | `offset` | `u64` |
| `8` | 4 | `length` | `u32` |
| `12` | 1 | `compress` | `u8` |
| `13` | `N` | `payload` | `bytes[N]` |

约束：

- `length` 表示本次希望写入的 raw 数据长度
- 这个 `raw` 只包含实际数据字节串，不包含通用业务头，也不包含 `WriteAt` 固定 body 头
- `length` 必须在 `1..64KiB`
- `payload` 字段承载对应 raw 数据的编码结果
- `compress=0` 时，`payload` 必须就是原始数据，且 `N == length`
- `compress=1/2/3/5/6` 时，`payload` 是对应压缩码的结果，且 `N <= 64KiB`，解压后长度必须等于 `length`
- `compress=255` 时，`payload` 必须正好是 `1` 字节，且解码结果为重复该字节值的整块数据

### 成功响应 body

- 固定为空

补充说明：

- 若这条数据面经过中间层桥接，`WriteAt` 的请求 body 与响应 `status_code` 语义保持不变

## SessionDataChangedNotice

### notice

- header `session_id` 为目标 session
- header `request_id = 0`
- body 固定为空

### 语义

- `SessionDataChangedNotice` 只表达底层数据内容已经变化
- 它不表示目标 session 失效
- 它不表示 metadata 已变化
- 它不直接等于容量变化或其他 media 事件
- 它是单向 notice，不等待回复
- 具体在哪条边上允许哪个方向，由各接口文档定义
- 若 notice 经中间层桥接，变化的只是目标 `session_id` 视角，不是 notice body 语义

## SessionCloseNotice

### notice

- header `session_id` 为目标 session
- header `request_id = 0`
- body 为 `reason_code`

### 语义

- `SessionCloseNotice` 只表达目标 session 已失效
- 它不直接等于关闭整条 connection
- 它是单向 notice，不等待回复
- 某条协议边的任意一端都可以主动发出它
- 当前允许的方向由具体接口文档定义
- 若目标 session 已不存在，接收方按幂等忽略
- 发起或收到关闭时，立即中止该 session 的排空和控制等待，无须等待 PauseAck。尚未发送的读写和控制请求不得在关闭后发出
- 已发送请求的迟到响应不能恢复该 session 或改变新 session 的状态
- 协议层不保证 graceful close
- `SessionCloseNotice` 是终止型控制帧，发送要求见 [连接层发送调度](README.md#连接层发送调度)
- 当前允许：
  - 已经进入同步处理链路的请求自然执行完成
  - 若 session 已关闭，后续回复可以直接丢弃
- 若某条链路存在中间层，它既可以桥接 close，也可以在本地故障路径中合成 close
- `reason_code` 只说明关闭事实来源，不区分该 close 是直接产生、经中间层桥接，还是由中间层合成

## 大块 I/O

共享数据面固定约束：

- 单个 `ReadAt / WriteAt` 的 raw 数据最大长度为 `64KiB`
- 这个长度只计算实际数据字节串，不计算通用业务头，也不计算 `ReadAt / WriteAt` 固定 body 头
- `ReadAt / WriteAt` 之外的消息不承载额外 `64KiB` 语义
- 需要大块 I/O 时，由发起端在本地协议实现层于 `ReadAt / WriteAt` 之外主动拆片
- 对端只处理单个 request，协议本身不承担跨 request 的业务重组

补充说明：

- `payload` 字段只承载单次 I/O 的一份编码结果，可能是 raw，也可能是压缩结果
- 单次 I/O 不做多段 `payload` 拆分或拼装

## 并发模型

共享数据面固定允许：

- 同一 connection 上多个 Active 会话并发读写
- Active 会话的读写与另一个 auth/open 过程并发
- 某一会话暂停时，其他会话独立执行读写和控制操作

建会话前仍禁止以下并发组合。

- auth 对 auth
- open 对 open
- auth 对 open

## Session 失效事实

协议层只定义失效事实，不定义宿主清理策略。

固定事实：

- client-gateway connection 死亡时，该 connection 下 session 全部失效
- route 死亡时，该 route 下 session 全部失效
- session 不定义独立 TTL；它只在 `SessionCloseNotice`、connection 死亡或 route 死亡时结束
- `SessionCloseNotice` 到达时，目标 session 已经失效

## SessionCloseNotice Reason

`SessionCloseNotice.reason_code` 当前定义如下：

| 码值 | 含义 |
| --- | --- |
| `1` | route lost |
| `2` | gateway shutdown |
| `3` | upstream session closed |
| `4` | client connection replaced |
| `5` | normal close |
| `6` | protocol error |

这些 reason code 只说明关闭事实来源，不定义 client 盘对象该如何清理。
