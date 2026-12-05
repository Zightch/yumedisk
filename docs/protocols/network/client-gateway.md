# Client-Gateway

## 定位

本文档只定义 `client <-> gateway` 的业务协议。

它不定义：

- rust-cli 如何组织连接池和盘对象
- gateway 内部如何保存 route / grant / session
- `SessionOpen` 失败时当前项目采用什么 reject 策略

## 基础约定

- 除特别说明外，所有多字节整数使用 `big-endian`
- `disk_id` 采用 `ASCII[16]`
- 变长字节字段统一采用 `u16be len + bytes[len]`
- 保留字段发送方必须写 `0`
- 保留字段接收方必须校验为 `0`

## 通用业务头

所有 `client-gateway` payload 都以固定头开始。

### 布局

固定长度：

```text
24 bytes
```

| 偏移 | 长度 | 字段 | 类型 | 说明 |
| --- | --- | --- | --- | --- |
| `0` | 1 | `protocol_version` | `u8` | 当前固定 `5` |
| `1` | 1 | `header_len` | `u8` | 当前固定 `24` |
| `2` | 1 | `op_code` | `u8` | 命令码 |
| `3` | 1 | `flags` | `u8` | response / notice 标志 |
| `4` | 2 | `status_code` | `u16` | request 时固定 `0` |
| `6` | 2 | `reserved` | `u16` | 固定 `0` |
| `8` | 8 | `request_id` | `u64` | 请求配对标识 |
| `16` | 8 | `session_id` | `u64` | session-scoped 命令使用 |

### flags

| bit | 名称 | 含义 |
| --- | --- | --- |
| `0` | `FLAG_RESPONSE` | response |
| `1` | `FLAG_NOTICE` | notice |

约束：

- request：两个 bit 都为 `0`
- response：只允许 `FLAG_RESPONSE`
- notice：只允许 `FLAG_NOTICE`
- 未知 bit 置位视为协议错误

### `request_id`

- request 必须非 `0`
- 同一条 connection 上，未完成 request 的 `request_id` 必须唯一
- response 必须原样回显 request 的 `request_id`
- notice 的 `request_id` 固定为 `0`

### `session_id`

- `AuthStart / AuthFinish / SessionOpen / ConnHeartbeat` 固定为 `0`
- `SessionDescribe / SessionPause / SessionResume / CompactRenegotiate / ReadAt / WriteAt` 必须带有效非 `0` `session_id`
- `SessionOpen` 成功响应在响应头写入新分配的 `session_id`
- `SessionDataChangedNotice` 在 notice 头中写目标 `session_id`
- `SessionCloseNotice` 在 notice 头中写目标 `session_id`

## 业务对象与字段位置

协议中四个常见标识的出现位置固定如下：

| 标识 | 所在位置 | 说明 |
| --- | --- | --- |
| `connection` | transport 连接本身 | 不在头里编码 |
| `request_id` | 通用头 | request-response 配对 |
| `auth_id` | `SessionOpen` body | 显式授权对象 |
| `session_id` | 通用头 | 已打开会话标识 |

`disk_id` 只出现在 `AuthStart` body 中，不在通用头中出现。

`ReadAt / WriteAt` 的请求与响应 body 细节见 [data-plane](data-plane.md)。

在这条边上，gateway 是混合模型：

- 控制面
  - `AuthStart / AuthFinish / SessionOpen / SessionPause / SessionResume / CompactRenegotiate / ConnHeartbeat`
- 共享数据面桥上的代理端点
  - `SessionDescribe / ReadAt / WriteAt`
- 生命周期 notice 桥接端点
  - `SessionDataChangedNotice / SessionCloseNotice`

因此固定约定为：

- gateway 可以校验通用 header、connection 状态与 session ownership
- gateway 可以改写 `request_id / session_id`
- gateway 不在这条边上重新定义第二套 `SessionDescribe / ReadAt / WriteAt` 业务 body 形状

## 操作码

| 码值 | 名称 | 方向 |
| --- | --- | --- |
| `0x01` | `AuthStart` | req/resp |
| `0x02` | `AuthFinish` | req/resp |
| `0x03` | `SessionOpen` | req/resp |
| `0x04` | `SessionDescribe` | req/resp |
| `0x05` | `SessionCloseNotice` | notice |
| `0x06` | `SessionDataChangedNotice` | notice |
| `0x07` | `SessionPause` | req/resp |
| `0x08` | `SessionResume` | req/resp |
| `0x09` | `CompactRenegotiate` | req/resp |
| `0x10` | `ReadAt` | req/resp |
| `0x11` | `WriteAt` | req/resp |
| `0x12` | `ConnHeartbeat` | req/resp |

## 连接层控制调度

在这条边上，以下消息视为控制帧：

- `AuthStart` request/response
- `AuthFinish` request/response
- `SessionOpen` request/response
- `SessionDescribe` request/response
- `SessionPause` request/response
- `SessionResume` request/response
- `CompactRenegotiate` request/response
- `ConnHeartbeat` request/response
- `SessionCloseNotice`

发送要求见 [连接层发送调度](README.md#连接层发送调度)。

## 核心状态码

### 通用成功

| 码值 | 含义 |
| --- | --- |
| `0x0000` | `OK` |

### 协议错误

| 码值 | 含义 |
| --- | --- |
| `0x1001` | 协议版本错误 |
| `0x1002` | 业务头非法 |
| `0x1003` | body 非法 |
| `0x1004` | 请求与当前 connection 状态不匹配 |
| `0x1005` | 不支持的 op |

### 认证与授权

| 码值 | 含义 |
| --- | --- |
| `0x1101` | 认证失败 |
| `0x1102` | challenge 过期 |
| `0x1103` | challenge 非法或不属于当前 connection |
| `0x1104` | `auth_id` 非法、已消费或已撤销 |
| `0x1105` | `auth_id` 过期 |

### 会话与 I/O

| 码值 | 含义 |
| --- | --- |
| `0x1201` | session 不存在、已关闭或 route 已失效 |
| `0x1203` | compact 版本集不匹配（任一侧缺版本 `0`） |
| `0x1204` | session 处于 Paused，拒绝 Pause 之后才到达的 `ReadAt` / `WriteAt` |
| `0x1205` | session 处于 Active 时拒绝 `CompactRenegotiate` |
| `0x1301` | 读写越界 |
| `0x1302` | 超过单次 raw 数据上限（见 [data-plane](data-plane.md)） |
| `0x1303` | 只读盘写入 |
| `0x1304` | 远端 I/O 失败 |

补充说明：

- `protocols/network` 不为 `SessionOpen` 定义统一失败业务语义
- 若某实现使用额外 session/open reject 状态码，它的业务含义由实现文档定义
- `0x1205` 只表示 `CompactRenegotiate` 在 Active 状态被拒绝：属于会话级错误，只拒绝当前 session 的这次请求，不关闭 connection，也不改变 session 状态；回到 Paused 后重发即可
- `0x1201` 也用于 gateway 的 Pause 入队 barrier 在 5 秒控制预算内未归零：这是 session 级失败，不关闭 connection，也不复用 `0x1205`

## 建会话前互斥规则

固定规则：

- 一条 connection 同时最多进行一个 auth 过程
- 一条 connection 同时最多进行一个 `SessionOpen` 过程
- auth 过程与 `SessionOpen` 过程互斥
- 已签发 `auth_id` 可以并存
- 已打开 session 可以并存
- 已打开 session 上的 `SessionDescribe / ReadAt / WriteAt` 不受 auth/open lane 互斥影响

## AuthStart

### 请求 body

固定长度 `16` 字节：

| 偏移 | 长度 | 字段 |
| --- | --- | --- |
| `0` | 16 | `disk_id` |

### 成功响应 body

| 偏移 | 长度 | 字段 | 类型 |
| --- | --- | --- | --- |
| `0` | 1 | `algo_version` | `u8` |
| `1` | 2 | `ttl_seconds` | `u16` |
| `3` | 16 | `salt` | `bytes[16]` |
| `19` | 2 | `challenge_token_len` | `u16` |
| `21` | `N` | `challenge_token` | `bytes[N]` |

约束：

- `challenge_token` 对 client 透明
- token 绑定当前 connection
- token 只能服务一次 auth 流程

## AuthFinish

### 请求 body

| 偏移 | 长度 | 字段 |
| --- | --- | --- |
| `0` | 2 | `challenge_token_len` |
| `2` | `N` | `challenge_token` |
| `2 + N` | 64 | `proof` |

### 成功响应 body

| 偏移 | 长度 | 字段 | 类型 |
| --- | --- | --- | --- |
| `0` | 8 | `auth_id` | `u64` |

## SessionOpen

### 请求 body

固定长度 `8` 字节：

| 偏移 | 长度 | 字段 | 类型 |
| --- | --- | --- | --- |
| `0` | 8 | `auth_id` | `u64` |

### 成功响应 body

固定为空，`session_id` 放在响应头。

- 成功后的 session 处于 Paused，compact 版本为 `0`
- `SessionOpen` 不携带 compact 版本集，也不返回 metadata
- 会话打开后，client 依次发送 `CompactRenegotiate` 和 `SessionResume`，再进入数据面

### 失败响应

协议层只定义“open 失败”这一事实，不定义：

- 失败类型分类
- 失败 body 结构
- 某个失败码是否表示可重试

这些都属于具体实现策略。

## SessionPause

### 请求

- header `session_id` 为目标 session
- body 固定为空

### 成功响应 body

固定为空。

### 时序规则

- client 发出 `SessionPause` 后不再发送新的 `ReadAt` / `WriteAt`；Pause 之前已经发出的请求继续有效。
- gateway 对每个 session 保持透明、按序转发：读循环按读入顺序标记 Pause 之前准入的 data 帧。客户侧 Pause 到达后，gateway 先等待这些已准入 data 请求全部进入 gateway→storer writer 的 normal 队列，再把 Pause 转发到 storer。该 barrier 只看入队顺序，不等响应，也不新增 wire 字段或 ack。
- 该 enqueue barrier 由连接运行时在绑定 transport writer 时（`BindRuntime`）为每条真实连接惰性创建，不依赖测试专用构造函数；连接解绑时清理。重复绑定复用同一个 barrier，重复解绑安全。
- gateway→storer 跳上的 `SessionPause` 使用 normal（有序）通道，因此会写在该 session 之前所有 data 帧之后；`SessionResume` / `CompactRenegotiate` 仍使用 urgent 通道。client 串行发送控制请求，所以控制帧之间的顺序仍然安全。
- 接收端对 Pause 之前读到的读写继续执行并完成，不因为 Pause 失败它们。它们的响应可以早于 pauseack，也可以被扣住直到 `SessionResume` 之后；barrier 不等待这些响应。
- 成功响应到达即表示 S→C 方向已经暂停：接收端不再为该 session 发送新的读写响应，直到 resume。
- `StatusSessionPaused (0x1204)` 只用于 Pause 之后才到达的 `ReadAt` / `WriteAt`，不用于 Pause 之前已经发出的请求。
- session 已经处于 Paused 时，重复发送仍然成功。
- 同一暂停语义同时适用于 client→gateway 和 gateway→storer 两跳；gateway 的入队 barrier 只存在于 client→gateway→storer 的转发路径。

Pause 不要求接收端等待已准入的数据任务全部完成，也没有 storer 侧排空预算或排空超时。client 的 5 秒控制预算覆盖 gateway 的入队 barrier 和两跳转发；barrier 在预算内没有归零时，gateway 按 session 级失败返回 `StatusSessionUnavailable (0x1201)`，不发明新状态码，也不复用 `StatusSessionActive (0x1205)`。

## SessionResume

### 请求

- header `session_id` 为目标 session
- body 固定为空

### 成功响应 body

固定为空。

- session 已经处于 Active 时，重复发送仍然成功
- 成功响应到达后，该 session 恢复执行 `ReadAt` / `WriteAt`

## CompactRenegotiate

### 请求 body

变长：

| 偏移 | 长度 | 字段 | 类型 |
| --- | --- | --- | --- |
| `0` | 1 | `version_count` | `u8` |
| `1` | `2 * N` | `compact_versions` | `u16[N]` |

- `compact_versions` 升序、去重、最多 `64` 个，必须包含版本 `0`
- 缺少版本 `0`、乱序、重复或长度不符都按 `BadBody` 拒绝
- 只在 session 处于 Paused 时成功；Active 状态返回 `StatusSessionActive (0x1205)`

### 成功响应 body

变长：

| 偏移 | 长度 | 字段 | 类型 |
| --- | --- | --- | --- |
| `0` | 2 | `selected_compact_version` | `u16` |
| `2` | 1 | `server_version_count` | `u8` |
| `3` | 1 | `warning` | `u8` |
| `4` | `2 * M` | `server_compact_versions` | `u16[M]` |

- `selected_compact_version` 是双方 `>0` 版本集的最大交集；没有时选 `0`
- 双方都有 `>0` 版本但没有共同 `>0` 版本时，`warning = 1`；任一侧只有 `{0}` 时 `warning = 0`
- 任一侧缺版本 `0` 返回 `StatusCompressionVersionMismatch (0x1203)`
- 响应成功后，该 session 后续 `ReadAt` / `WriteAt` 使用 `selected_compact_version`
- 安装版本前的 data 排空等待是 close-aware 的：如果等待期间该 session 的 close notice 已被读入、close barrier 已开始，等待立即返回失败而不要求 `dataPending` 归零。此时 gateway 不安装新版本、不把 renegotiate 视为成功；storer 按 session 级失败应答并继续处理排在其后的 close notice。触发条件是 close 已开始或 runtime 已停止，不是超时。

## SessionDescribe

### 请求

- header `session_id` 为目标 session
- body 固定为空

### 成功响应 body

固定长度 `28` 字节：

| 偏移 | 长度 | 字段 | 类型 |
| --- | --- | --- | --- |
| `0` | 8 | `disk_size_bytes` | `u64` |
| `8` | 2 | `flags` | `u16` |
| `10` | 2 | `reserved` | `u16` |
| `12` | 16 | `backend_id` | `bytes[16]` |

当前定义的 flag：

- bit0：只读

`backend_id` 的协议语义固定为：

- session 可见 backend 身份
- client 只能做等值比较，不能解释其内部结构
- 不保证跨 storer 重启后保持不变

补充说明：

- 这条边上的 `SessionDescribe` body 语义与 `gateway-storer` 边上的 route-facing `SessionDescribe` 一致
- gateway 不在这条边上生成另一份不同形状的 metadata body
- 共享数据面的单次 raw 数据语义统一见 [data-plane](data-plane.md)

## ConnHeartbeat

固定约定如下：

- 方向：`client -> gateway`
- `session_id = 0`
- request body 为空
- success response body 为空

它只表示 connection 级保活，不表示某个 session 保活。

若实现把 `ConnHeartbeat` 超时判定为 connection 死亡，这属于允许实现策略。

`ConnHeartbeat` 的 request 与 response 属于控制帧，发送要求见 [连接层发送调度](README.md#连接层发送调度)。

## SessionDataChangedNotice

### 主动发起方向

在这条边上，当前方向固定为：

- `gateway -> client`

### notice body

- 固定为空

### 语义

- `SessionDataChangedNotice` 是 dedicated data notice，不复用 close
- notice 头 `session_id` 指向目标 session
- notice 一旦送达，只表示目标 session 的底层数据内容已经变化
- 它不表示 session 已失效
- 它不表示 metadata 已变化
- 它不等待回复
- 它可以经 gateway 桥接到 client，但桥接不会改变 notice body 语义

## SessionCloseNotice

### 主动发起方向

在这条边上，协议层允许：

- `client -> gateway`
- `gateway -> client`

主动发出 `SessionCloseNotice`。

当前项目只要求这两个方向，不要求其他附加 close 分支。

### notice body

固定长度 `2` 字节：

| 偏移 | 长度 | 字段 | 类型 |
| --- | --- | --- | --- |
| `0` | 2 | `reason_code` | `u16` |

### reason code

`reason_code` 码表见 [data-plane](data-plane.md#sessionclosenotice-reason)。

### 语义

- `SessionCloseNotice` 是这条边上的唯一 close 语义
- notice 一旦发出，发送方不等待回复
- notice 一旦送达，就表示目标 session 已经失效
- `SessionCloseNotice` 是终止型控制帧，发送要求见 [连接层发送调度](README.md#连接层发送调度)
- 若目标 session 已不存在，接收方按幂等忽略
- `gateway -> client` 的 close 可以来自：
  - 上游 session close 的桥接
  - gateway 本地故障时的合成 close
- `client -> gateway` 的 close 用于请求关闭当前 session；当 gateway 继续把它转到上游时，应保留原始 notice body 语义
- `reason_code` 只说明 close 事实来源，不区分该 notice 是直接产生、经中间层桥接，还是由中间层合成
