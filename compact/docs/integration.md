# 接入方式

模块稳定后再改 `network-core` 和 `server`。当前生产代码保持原样。

## 顺序

1. 用当前策略跑一份基线报告，提交到 `compact/rust/target/` 之外的位置或作为发布附件。
2. 两侧先接入**解码**：能解 0、1、2、255，也能解 3、4。
3. 两侧再接入**编码**：策略可以开始返回 3、4。
4. 删除原来的 `encode_data_plane_payload_with_config`、
   `try_zstd_payload`、`minimum_compression_savings` 等重复实现。
5. 跑协议测试和端到端场景，确认 wire 字节下降且没有新增解码错误。

第 2 步完成前，任何一侧都不能发送 3 或 4。

## network-core

`windows/network-core/Cargo.toml`：

```toml
[dependencies]
compact = { path = "../../compact/rust" }
```

`protocol_client/io.rs`：

- `ReadAtResponse::decode_response` 调用
  `context.decode(body[0], &body[1..], expected_length)`；
- `WriteAtRequest::encode_request_with_config` 调用
  `context.encode_with_fallback(codec, &self.data)`；
- 解码错误统一映射为 `ProtocolClientError::InvalidBody(labels.*)`；
- `CodecContext` 不是 `Sync`，按连接或按编解码线程持有，不要每次请求新建。

压缩码选择：

```rust
let codec = compact::select_for(&data, profile);
let encoded = context.encode_with_fallback(codec, &data)?;
```

`profile` 从运行配置读取，默认 `Balanced`。

## server

`server/go.mod`：

```go
require yumedisk/compact v0.0.0

replace yumedisk/compact => ../compact/go
```

`internal/proto/compression.go`：

- `encodeDataPlanePayloadWithConfig` 改为调用
  `encoder.EncodeWithFallback(compact.SelectFor(data, profile), data)`；
- `decodeDataPlanePayload` 改为调用
  `encoder.Decode(compress, payload, int(expectedLength))`；
- 错误映射为现有的 `ErrSessionBody`；
- `Encoder` 不是并发安全的。按连接持有，或用 `sync.Pool` 在 goroutine 之间复用。

```go
var encoderPool = sync.Pool{
    New: func() any {
        encoder, _ := compact.NewEncoder()
        return encoder
    },
}

encoder := encoderPool.Get().(*compact.Encoder)
defer encoderPool.Put(encoder)
```

`NewEncoder` 的错误不能在 `sync.Pool.New` 里静默吞掉。接入时在启动阶段预创建至少
一个 encoder，确认初始化成功后，再允许 `Pool.New` 使用同一个构造路径；初始化失败
应让进程启动失败。

## 档位配置

两侧配置项同名，取值 `cpu` / `balanced` / `network`，默认 `balanced`。
当前客户端和服务端的 `compression_enabled` 语义保持不变：

- 关闭压缩：直接走 raw，不调用策略；
- 打开压缩：调用策略和收益回退。

`compression_enabled` 的默认值差异（服务端默认开、客户端默认关）在接入时一并统一，
否则会出现单向压缩。具体默认值由产品决定，接入前先定下来。

## 测试

- `compact/rust`：`cargo test --features bench`
- `compact/go`：`go test ./...`
- `network-core`：原有协议测试中直接断言压缩码和 body 的用例需要按新策略更新；
  断言“解码后字节一致”的用例保持不变。
- `server`：`internal/proto/compression_test.go` 同样区分解码一致性和编码码值。
- 端到端：至少覆盖 `random-4k-cache-off`、`random-4k-cache-32k`、
  `sequential-1m` 三类请求，确认 wire 字节和延迟变化方向与座子一致。

## 回退

新码只在双方都支持解码后发送。需要回退时：

- 把策略档位调回 `cpu`，或关闭压缩；
- 不需要回滚 wire format，也不需要改协议版本号；
- 已发送的 3、4 载荷仍由新解码器处理。
