# 会话内压缩重协商（pause / resume / renegotiate）设计草案

状态：讨论中（2026-11-13）。

## 1. 目标与不变量

- 压缩允许在挂载中更改；cache 仍保持“挂载后不能动”。
- 会话打开后默认 **Paused + compact v0**（硬编码，不靠 open 协商）。
- 只有 Working 状态允许读写；只有 Paused 状态允许压缩重协商。
- Pause / Resume / Renegotiate 只能由客户端发起；服务端发 Pause/Resume 视为
  协议错误。
- Paused 不设时长上限；心跳正常即表示会话正常，与是否暂停无关。
- 一次版本切换前后，不允许存在用旧版本编码、尚未被服务端消费的帧。
- 重新协商失败时保持旧版本，会话仍可 Resume 回到工作状态。

## 2. 新报文

全部走控制/紧急车道（与 heartbeat、SessionClose 同级）。

| 报文 | 方向 | body | 响应 |
| --- | --- | --- | --- |
| `SessionPause` | 客户端 → 服务端 | 空 | `PauseAck`（urgent） |
| `SessionResume` | 客户端 → 服务端 | 空 | `ResumeAck`（urgent） |
| `CompactRenegotiate` | 客户端 → 服务端 | 版本集（编码与旧 open 的 `compact_versions` 相同） | `selected u16` + 服务端版本集 + `warning u8` |

- 只实现“同意暂停”。服务端在合法状态下必须同意；不能同意（状态不合法、
  请求格式错误）按协议错误关闭，不提供“不同意”响应。
- Pause/Resume 的 Ack 和请求一样走 urgent 车道。
- 新 op code，协议版本升一版；**不兼容旧客户端/旧服务端**（按开发原则的
  激进更新，只有明确要求兼容的地方才做兼容分支）。
- `SessionOpen` 的请求/响应去掉 compact 版本字段；服务端不再在 open 里选版本。
- 重协商响应里的 `selected` 规则沿用原来的：`max((client ∩ server) - {0})`；
  没有 `>0` 交集选 0；双方都有 `>0` 但无交集时带 warning。

## 3. 会话状态机

状态：`Paused`、`Working`。打开后进入 `Paused(v0)`。

| 当前状态 | 允许的帧 | 禁止的帧 |
| --- | --- | --- |
| Paused | heartbeat、SessionClose、SessionDescribe、Renegotiate、Resume，以及这些请求的响应/notice | ReadAt、WriteAt、SessionPause |
| Working | ReadAt、WriteAt、heartbeat、SessionClose、SessionDescribe、Pause | Resume、Renegotiate |

- Paused 下收到 ReadAt/WriteAt：返回 `ErrSessionPaused`（不关会话）；
  连续/大量违规可升级为关闭。
- Working 下收到 Resume/Renegotiate：返回 `ErrSessionActive`（不关会话）。
- 服务端收到 Pause/Resume：协议错误，记录并关闭连接（“未定义行为”取最保守处理）。
- notice（SessionDataChanged、SessionCloseNotice）两种状态都允许。

### 时序：新会话

```
client                          server
  SessionOpen  ───────────────▶
               ◀──────────────  SessionOpenResp (session_id)
  [Paused(v0)]
  CompactRenegotiate {0,1,2,3} ▶
               ◀──────────────  selected=3
  SessionResume ──────────────▶
               ◀──────────────  ResumeAck
  [Working(v3)]
```

压缩关的客户端可以跳过 Renegotiate，直接 Resume（会话保持 v0）。

### 时序：挂载中改压缩

```
[Working(v3)]
  客户端先停数据面生产者和 cache writeback
  SessionPause ───────────────▶
               ◀──────────────  PauseAck（已进入 Paused，停住 normal 队列）
  [Paused]
  CompactRenegotiate {0}      ▶
               ◀──────────────  selected=0
  SessionResume ──────────────▶
               ◀──────────────  ResumeAck
  [Working(v0)]
```

### 时序：重连

恢复的会话同样进入 `Paused(v0)`；客户端按当前磁盘的 compression/cache 档
重新 Renegotiate + Resume。cache 的脏块在 Resume 后才继续写回。

## 4. 排序与屏障

这是整个设计最容易出错的地方。

1. **停生产者**：客户端先把数据面调用方和 cache 的 flush/scan 停住（cache 不必
   flush，只需停止新的 enqueue）；否则 Pause 之后还会有新帧进来。
2. **writer 闸门**：Pause 入队时把该会话的 normal 队列标记为暂停，之后不再写入
   任何该会话的读写帧；Pause 走 urgent 车道，可以插到已排队的 normal 帧前面。
3. **已排队但未发送的帧**：它们是用旧版本编码好的，但 0/255 是全局码。发生
   重协商时，把压缩帧全部解码回 raw（code 0），solid-byte（255）和 raw 保持，
   **不重新尝试压缩**；没有重协商就保持原样、不解码。这样队列里的帧与版本
   无关，Resume 后按当前版本直接发送。解码发生在客户端决定重协商之后、
   切换 context 之前。
4. **服务端镜像**：PauseAck 也走 urgent 车道；同意暂停后服务端同样停住该会话的
   normal 响应队列，不再发送数据面响应。若随后 Renegotiate 换了版本，服务端把
   队列里的读响应从旧编码**解码回 raw**（0/255 保持），**不按新版本重新压缩**，
   Resume 后直接发 raw；和客户端队列帧的处理完全一致。注意读响应 body 只有
   `code + payload`，解码需要原始长度：队列项必须带上该请求的 `raw_len`。
5. **已发送、未响应的请求**：数据面等待本来就没有超时，Pause 期间就让它们挂着；
   服务端可以继续处理，但响应留在队列里不发。Resume 之后这些响应正常发回；
   若中间重协商过，它们是 raw。写请求的响应只是状态帧，不涉及版本。
6. **PauseAck 的含义**：服务端已进入 Paused 并停住该会话的 normal 队列；
   不要求把在途请求的响应发完（它们挂到 Resume 后）。客户端收到 PauseAck
   后才发 Renegotiate。
7. **Renegotiate 的原子性**：服务端在回响应之前把会话版本切到 `selected`；
   客户端收到响应后重建 compact context 池；两边都不存在旧版本的在途帧。
8. **Resume**：服务端处理 Resume 时切回 Working；客户端必须等到 `ResumeAck`
   之后才能继续发送排队中的帧。由于 TCP 有序，之后的数据帧一定在 Resume
   之后到达。

## 5. 组件改动

- **客户端**：会话状态机（Paused/Working）、按 session id 的数据面闸门、
  cache 暂停钩子、compact context 池按版本重建、重连流程插入
  Renegotiate+Resume。
- **网关**：保持透明转发，不解释版本、不维护暂停状态；Pause/Resume/
  Renegotiate 和其它控制帧一样按 session id 路由到 storer。连接上可以有多条
  会话，互不影响。
- **storer**：按会话维护 Paused/Working 状态；会话版本可原子更新；数据面
  handler 检查会话状态；控制帧处理 Pause/Resume/Renegotiate；context 池按版本
  取；重协商时把 normal 队列里的读响应解码回 raw（不重新压缩）。
- **传输 writer**：按 session id 的暂停闸门（一连接多会话，只停目标会话的
  normal 帧）；队列项带 `raw_len`（服务端解码回 raw 用）；urgent 车道承载
  Pause/Ack/Resume/Renegotiate。
- **协议**：op code 和协议版本；`SessionOpen` 去掉版本字段。
- **日志/统计**：会话打开时记录 `v0`，重协商时记录 `old -> new`；wire 统计
  按版本分桶（可选）。

## 6. 错误、超时与边界

- Paused 不设时长上限：心跳正常就表示会话正常，与暂停状态无关。
- `PauseAck` / `ResumeAck` 用控制请求超时（当前 `CONTROL_REQUEST_TIMEOUT` = 5 s）；
  超时视为**协议错误**，关闭会话/连接。服务端必须明确同意暂停，不提供
  “不同意”响应。
- 数据面在途请求没有超时（现有 `send_request_and_wait` 本来就无超时），
  Pause 期间挂起，Resume 后继续。
- 重协商无 `>0` 交集：`selected=0`，保持 Paused；客户端可 Resume 到 v0。
- 重协商请求格式错误：`BadBody`，保持 Paused。
- 重复 Pause / 重复 Resume：按状态表判违规（Paused 不允许 Pause，Working
  不允许 Resume）。
- 服务端全局压缩关：重协商只能选 0；客户端按 0 继续。
- 只读盘、cache 关等组合不受影响：状态机只关心压缩维度。

## 7. 待讨论

1. **闸门的作用域**：当前模型已经是“一连接多会话”，闸门必须按 session id
   过滤，只停目标会话的 normal 帧，不能阻塞同连接的其他会话。这是硬要求，
   不是可选项。
2. **服务端排队响应的 raw_len**：解码回 raw 需要原始长度，队列项要加这个字段；
   确认放在传输层队列而不是数据面缓存。
3. **重协商成本**：只有解码成本，没有重新压缩成本；队列长度有界，预期可接受。
4. **初始 open**：已决定不带任何压缩信息；初始协商走独立帧，接受多一个 RTT。
