# 会话内压缩重协商（pause / resume / renegotiate）设计草案

状态：讨论中（2026-11-13）。

## 1. 目标与不变量

- 压缩允许在挂载中更改；cache 仍保持“挂载后不能动”。
- 会话打开后默认 **Paused + compact v0**（硬编码，不靠 open 协商）。
- 只有 Working 状态允许读写；只有 Paused 状态允许压缩重协商。
- Pause / Resume / Renegotiate 只能由客户端发起；服务端发 Pause/Resume 视为
  协议错误。
- 一次版本切换前后，不允许存在用旧版本编码、尚未被服务端消费的帧。
- 重新协商失败时保持旧版本，会话仍可 Resume 回到工作状态。

## 2. 新报文

全部走控制/紧急车道（与 heartbeat、SessionClose 同级）。

| 报文 | 方向 | body | 响应 |
| --- | --- | --- | --- |
| `SessionPause` | 客户端 → 服务端 | 空 | `PauseAck` |
| `SessionResume` | 客户端 → 服务端 | 空 | `ResumeAck`（可选，见待定） |
| `CompactRenegotiate` | 客户端 → 服务端 | 版本集（编码与旧 open 的 `compact_versions` 相同） | `selected u16` + 服务端版本集 + `warning u8` |

- 新 op code，协议版本升一版；旧服务端收到新 op 会拒绝，客户端需要按协议版本
  决定是否使用新流程（或只和新服务端配对）。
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
               ◀──────────────  PauseAck（服务端已排空旧版本请求）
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
3. **已排队但未发送的帧**：它们是在入队前就用旧版本编码好的，**不能留到
   Resume 后再发**（会按新版本解码而失败）。两种处理：
   - 推荐：Pause 时丢弃该会话已排队未发送的 normal 帧，给调用方返回可重试的
     `SessionPaused`；cache/驱动在 Resume 后重试（脏块还在）。
   - 或者：在发 Pause 之前等队列完全排空（需要额外的排空协议/等待）。
4. **已发送、未响应的帧**：服务端按旧版本处理，响应正常返回；客户端在收到
   `PauseAck` 之前收完这些响应。服务端在 `PauseAck` 之后不再发该会话的
   数据面响应。
5. **PauseAck 的含义**：服务端已处理完 Pause 之前收到的所有数据面请求，且
   会话已进入 Paused。客户端收到后才发 Renegotiate。
6. **Renegotiate 的原子性**：服务端在回响应之前把会话版本切到 `selected`；
   客户端收到响应后重建 compact context 池；两边都不存在旧版本的在途帧。
7. **Resume**：服务端处理 Resume 时切回 Working；由于 TCP 有序，后续数据帧
   一定在 Resume 之后到达。客户端收到 ResumeAck 后重启生产者和 cache 写回。

## 5. 组件改动

- **客户端**：会话状态机（Paused/Working）、数据面闸门、cache 暂停钩子、
  compact context 池按版本重建、重连流程插入 Renegotiate+Resume。
- **网关**：只做控制帧透传，不解释版本；会话版本仍由 storer 会话记录持有。
- **storer**：会话版本改成可原子更新；数据面 handler 检查会话状态；控制帧
  处理 Pause/Resume/Renegotiate；context 池按版本取。
- **协议**：op code 和协议版本；`SessionOpen` 去掉版本字段。
- **日志/统计**：会话打开时记录 `v0`，重协商时记录 `old -> new`；wire 统计
  按版本分桶（可选）。

## 6. 错误、超时与边界

- 重协商无 `>0` 交集：`selected=0`，保持 Paused；客户端可 Resume 到 v0。
- 重协商请求格式错误：`BadBody`，保持 Paused。
- Pause 后客户端崩溃/长时间不 Resume：建议服务端在 N 秒（例如 30 s）后关闭
  会话，避免永久占着；具体值待定。
- 重复 Pause / 重复 Resume：按状态表判违规（Paused 不允许 Pause，Working
  不允许 Resume）。
- 服务端全局压缩关：重协商只能选 0；客户端按 0 继续。
- 只读盘、cache 关等组合不受影响：状态机只关心压缩维度。

## 7. 待讨论

1. **初始 Paused 的代价**：每个新会话多一次 Renegotiate+Resume 往返（约 1 RTT）。
   是否允许在 open 请求里带一个“初始期望版本”的 hint（不是协商，只是避免
   额外 RTT）？还是接受这个成本换清晰的状态机？
2. **已排队帧的处理**：丢弃并让调用方重试，还是先排空再 Pause？前者削峰快，
   后者实现简单。
3. **Resume 是否需要 Ack**：TCP 有序可以保证 Resume 先于后续数据；Ack 只是
   让客户端确认服务端已切换。我倾向要 Ack，便于错误处理。
4. **闸门的作用域**：当前客户端是一连接一会话；如果未来一连接多会话，闸门
   必须按 session id 过滤，不能阻塞其他会话。
5. **协议版本迁移**：新 op 需要协议版本升版；旧客户端/旧服务端是否要同时
   兼容（新服务端对旧协议保留 open 协商）？
6. **Pause 超时**的值，以及超时后是关闭会话还是仅标记失效。
