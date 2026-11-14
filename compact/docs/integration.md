# 接入方式

本文记录 `network-core` 和 `server` 当前的接入位置、版本门槛和回退方法。

## 依赖

`windows/network-core/Cargo.toml`：

```toml
[dependencies]
compact = { path = "../../compact/rust" }
```

`server/go.mod`：

```go
require yumedisk/compact v0.0.0

replace yumedisk/compact => ../compact/go
```

## 客户端

`windows/network-core` 在数据面按 session 当前版本编解码：

- `disk_session/data_plane.rs` 用 `CompactContext` 解码 `ReadAt` 响应，编码 `WriteAt` 请求；
- 版本 `0` 直接处理 raw/solid，不进入 `CompactContext`；
- 一个 session 持有一个 `CompactContext`，不按请求重建；
- 解码失败映射为 `InvalidBody`，不把错误载荷交给上层。

客户端按挂载 cache 档和压缩开关决定广告版本集：

- 压缩关：`{0}`
- 压缩开 + cache 关：`{0, 1, 2}`
- 压缩开 + cache 开：`{0, 1, 2, 3}`

`SessionOpen` 打开后 session 固定是 Paused + 版本 `0`。客户端随后发送
`CompactRenegotiate`，把广告版本集交给服务端；收到选中版本后发送 `SessionResume`，
再进入 `SessionDescribe` 和数据面。

运行中切换 cache 或压缩开关时，客户端调用 `DiskSession::renegotiate_compact`：

1. 停止新的数据请求进入；
2. 发送 `SessionPause`；
3. 等待 pause 响应；
4. 把该 session 已排队但未发送的压缩帧改写为 raw；
5. 发送 `CompactRenegotiate`；
6. 发送 `SessionResume`；
7. 恢复数据请求。

后续新进入队列的请求使用重协商后的版本。

## 服务端

服务端在两个位置接入：

- `server/internal/proto/compression.go` 提供与 Go `compact` 包之间的编解码；
- `server/internal/storer/gateway/data_plane_semantics.go` 按 session 当前版本处理
  `ReadAt` / `WriteAt`，并处理 `CompactRenegotiate`。

服务端能力集由 `proto.ServerCompactVersions` 决定：

- `compression_enabled = true`：`{0, 1, 2, 3}`
- `compression_enabled = false`：`{0}`

会话打开时同样处于 Paused + 版本 `0`。服务端只在 Paused 状态接受
`CompactRenegotiate`，选中双方最大公共 `>0` 版本；没有公共版本时选 `0`，并在双方都有
`>0` 版本时返回 `warning = 1`。

`SessionPause` 的成功响应要等该 session 已准入的数据任务完成并排空后发送。
重协商成功后，服务端把该 session 已排队但未发送的读响应帧改写为 raw，并把新版本用于
后续请求。

## 并发与上下文

`CompactContext` / `compact.Context` 不是并发安全的编解码器容器：

- 客户端按 session 持有 `CompactContext`，同一 session 的请求由该对象串行取上下文；
- 服务端按版本各用一个 `sync.Pool` 复用 `compact.Context`，`Get` / `Put` 在同一笔请求内成对出现，同一个 `Context` 不会同时被两个 goroutine 使用。

## 测试

- `compact/rust`：`cargo test --features bench`
- `compact/go`：`go test ./...`
- `network-core`：协议测试断言解码后字节一致，并区分解码一致性与压缩码值；
- `server`：`internal/proto/compression_test.go` 覆盖 code 边界和版本拒绝；
- 端到端：覆盖 cache 关 / cache 开的 4K 随机读写与顺序读写，确认 wire 字节和延迟变化
  方向与座子一致。

## 回退

- 关闭挂载 cache 后重新协商，客户端广告集退回 `{0,1,2}`；
- 关闭压缩后服务端能力集退回 `{0}`；
- 两种回退都不改 wire format，也不改协议版本号；
- 已经发出的旧版本帧由接收端按该 session 的当前版本解码。
