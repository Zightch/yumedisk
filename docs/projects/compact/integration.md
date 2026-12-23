# 接入方式

本文记录 `network-core`、宿主适配器和 `server` 当前的接入位置、版本门槛和回退方法。

## 依赖

共享宿主适配层 `windows/host-media/Cargo.toml` 中与 compact 相关的依赖：

```toml
[dependencies]
compact = { path = "../../compact/rust" }
network_core = { path = "../../network-core" }
```

`network-core` 本身不依赖 `compact`、`cache` 或开关配置，只依赖注入的
`network_core::PayloadCodec` 端口。

`server/go.mod` 中的 compact 依赖：

```go
require yumedisk/compact v0.0.0

replace yumedisk/compact => ../compact/go
```

## 客户端与共享适配器

应用层按逻辑会话持有一份 `Arc<compact::CompactSession>`，创建时传入初始 cache 和压缩
开关：

```rust
let compact = Arc::new(compact::CompactSession::new(cache_enabled, compression_enabled));
let codec = Arc::new(host_media::CompactCodec::new(Arc::clone(&compact)));
```

`host_media::CompactCodec` 只做 `PayloadCodec` 接口转换：

- `advertised_versions()` 直接读取同一 `CompactSession` 当前的开关结果；
- `encode(version, input, bandwidth_gbps)` 直接调用同一句柄的 `compact::CompactSession::encode`；
- `decode(version, encoded, expected_len)` 直接调用同一句柄的 `compact::CompactSession::decode`；
- 错误映射为 `network_core::CodecError` 的固定类别，不解析 compact 错误文本：
  - 编码：`UnsupportedVersion` -> `UnsupportedVersion`；`UnknownCodec` -> `EncodeFailed`；
    输入或策略不适用错误（raw 超限、空输入、非 solid、变换对齐不适用）-> `InvalidInput`；
    其他编码器失败（含 `EncoderUnavailable`、输出超限）-> `EncodeFailed`；
  - 解码：`UnsupportedVersion` -> `UnsupportedVersion`；`UnknownCodec` ->
    `UnsupportedCompress { version, compress }`；仅调用方 `expected_len` 越界 ->
    `InvalidInput`；长度/body/解压/变换等对端 wire 畸形统一 -> `DecodeFailed`；
- 不复制 compact 策略、版表或上下文池。

同一个 `Arc<CompactSession>` 同时用于应用更新和注入 `NetworkSessionRequest.codec`。应用
修改 cache/压缩开关后，先更新这份 compact 句柄（`set_cache_enabled` /
`set_compression_enabled`），它自己重算广告版本表，再通知逻辑会话按需刷新。

版本选择与协议：

- 版本 `0` 由 `network-core` 原生处理 raw/solid，不进入 `CompactCodec`；
- 版本 `1/2/3` 按注入端口的 `advertised_versions()` 协商；
- 压缩开关关闭：`{0}`；
- 压缩开关开启、cache 关闭：`{0, 1, 2}`；
- 压缩开关开启、cache 开启：`{0, 1, 2, 3}`；
- `CompactSession` 的配置更新只影响后续广告和协商；显式 `encode`/`decode` 仍接受
  `1/2/3`，直到协议会话完成切换。

初始打开顺序：

```text
SessionOpen（Paused，版本 0）
  -> CompactRenegotiate(当前广告集)
  -> SessionResume
  -> SessionDescribe
  -> 数据面
```

运行中更新开关时，应用更新 compact 句柄，然后调用 `DiskSession::refresh_compact()`：

1. 读取并校验注入端口的广告版本集（本地 codec 错误不暂停、不断连）；阻止新的读写
   准入，等待已入队的数据帧全部发出；
2. 发送 `SessionPause`（无超时），等待对端在排空后返回 PauseAck；确认旧数据响应
   都已完成，并等待已提交的数据请求全部结算；
3. 发送 `CompactRenegotiate`（默认使用 `control_timeout`，5 秒）；
4. 校验服务端选中版本在广告集内，并提交选定版本；
5. 发送 `SessionResume`（同一步的超时），成功后保存选定版本并恢复读写准入；之后的
   新请求使用新版本。

宿主（rust-cli、tauri-client）在目标版本等于 `DiskSession::compact_version()` 时会
跳过 `refresh_compact()`；`network-core` 的 `refresh_compact` 每次都执行上述控制
事务。`network-core` 不重写已排队的旧版本数据帧：旧请求在原版本下结算完成后才进行
协商；协议或状态错误会使当前绑定失效，自动重连会话重建绑定，固定会话终结。

`CompactSession` 线程安全，内部维护最多保留 8 个空闲上下文的有界池，`network-core`
可以并发调用端口编解码。单次 raw 数据和编码后载荷上限都是 64 KiB。Rust
`CompactSession` 对超限、未知版本、保留码 `4` 和畸形输入返回固定 `ErrorKind`；空输入
编码返回 raw 空体。编码侧如果输入超过 64 KiB，返回 `RawTooLarge`；输入在范围内时，
压缩结果超过 64 KiB、未过收益线、变换对齐不适用或变换未过收益线视为策略回退，
版本 2/3 按特征档先尝试变换或表码，最终回退 raw；`EncoderUnavailable` 等内部编码
错误直接返回错误，由 `network-core` 作为本地编解码/I/O 错误处理，不发送 `closeNotice`，
也不视为会话或连接损坏。

## 服务端

服务端在三个位置接入 Go `compact`：

- `server/internal/proto/session.go` 定义版本集、校验和最高公共版本选择；
- `server/internal/proto/compression.go` 按版本隔离 `compact.Context` 的 `sync.Pool`，
  处理 raw/solid 直通和编解码；
- `server/internal/storer/gateway/data_plane_semantics.go` 按 session 当前版本处理
  `ReadAt` / `WriteAt`，并处理 `CompactRenegotiate`。

空输入和全同字节在借用 `Context` 前处理；其他数据交给 `Context.EncodeMixedAt`。
`encodeDataPlanePayloadForVersion` 在上下文借用或编码出错时回退 raw；解码错误返回
`ErrSessionBody`。解码时 Go `Context` 的变换对齐失败返回普通 error，server 按无效 body
处理；编码路径上变换失败则回退到表码或 raw。

服务端能力集由 `proto.ServerCompactVersions` 决定：

- `compression_enabled = true`：`{0, 1, 2, 3}`
- `compression_enabled = false`：`{0}`

会话打开后处于 Paused + 版本 `0`。服务端只在 Paused 状态接受
`CompactRenegotiate`，选中双方最大公共 `>0` 版本；没有公共版本时选 `0`，并在双方都有
`>0` 版本时返回 `warning = 1`。

`SessionPause` 的成功响应要等该 session 已准入的数据任务完成并排空后发送；重协商只提交
后续请求使用的版本，不对已发出的帧做队列改写。失败或状态不确定时按协议关闭/终止对应
会话，不猜测版本。

## 并发与上下文

- Rust `CompactSession` 内部维护有界上下文池，每次压缩/解压借出并归还一个上下文，
  raw/solid 不借用上下文；配置开关是原子值，修改只影响后续广告和协商；
- Go `compact.Context` 不是并发安全的，服务端按版本各用 `sync.Pool` 复用，`Get`/`Put`
  在同一请求内成对出现，同一个 `Context` 不会同时被两个 goroutine 使用；raw/solid
  在借用上下文前处理。

## 测试

- `compact/rust`：`cargo test` 与 `cargo test --features bench`
- `compact/go`：`go test ./...`
- `host-media`：`cargo test` 覆盖 `CompactCodec` 与 `network-core` 会话的句柄共享、
  四组开关、版本广告和刷新
- `network-core`：协议约束、控制事务、版本校验和写路径测试（注入测试 codec，不依赖 compact）
- `server`：`internal/proto/compression_test.go` 覆盖压缩码范围、编解码回退、长度校验和
  版本拒绝；64 KiB 读写上限由 `internal/storer/session/service_test.go` 覆盖
- 端到端组合验证记录在 `docs/validation/` 下的 cache/压缩测量文档中。

## 回退

- 关闭压缩开关后更新 compact 句柄并刷新，广告集退回 `{0}`；
- 关闭 cache 但保留压缩时广告集退回 `{0,1,2}`；
- 服务端关闭压缩时能力集退回 `{0}`；
- 回退都不改 wire format，也不改协议版本号；已经发出的旧请求按原版本完成，切换成功后
  新请求使用服务端选中的新版本。
