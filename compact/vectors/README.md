# 一致性向量 v1

`v1/` 下的文件用来固定 wire format，并证明 Rust 和 Go 能解码对方生成的 body。

## 文件

| 文件 | 生成方 | 内容 |
| --- | --- | --- |
| `inputs.json` | Rust `compact-vectors` | 输入名称、类别、长度、base64 字节、SHA-256 |
| `rust-encodings.json` | Rust `compact-vectors` | 每条输入 × 每个可用候选的 body、压缩码、明文 SHA-256 |
| `go-encodings.json` | Go `cmd/compact-vectors` | 同上，由 Go 编码器生成 |
| `malformed.json` | Rust `compact-vectors` | 畸形 body、期望长度、期望错误类别 |

`inputs.json` 是两侧共同的输入来源。`rust-encodings.json` 和 `go-encodings.json`
使用同一套字段，因此 Rust 测试可以解码 Go 的 body，Go 测试可以解码 Rust 的 body。

编码字节不要求两侧相同。zstd 的不同实现会产出不同的合法流，测试只校验
“解码后明文字节和 SHA-256 一致”。

## 测试怎么用

- Rust：`compact/rust/tests/vectors.rs`，运行 `cargo test --features bench`；
- Go：`compact/go/codec_test.go`，运行 `go test ./...`。

覆盖内容：

- 所有输入的长度和哈希；
- 两个方向的所有编码都能解码；
- 畸形输入的失败类别一致。

## v2 向量

`v2/` 固定版本 2 的码表：`0/1/2/3/4/5/6/255`。`4` 是已删除实现留下的空号，
只用于验证 v2 Context 会拒绝它；不得重新分配。
文件与 v1 相同，另有 `policy.json`：

| 文件 | 内容 |
| --- | --- |
| `inputs.json` | 与 v1 相同的 18 条输入 |
| `rust-encodings.json` / `go-encodings.json` | 每条输入 × 版本 2 候选码的 body（含 5 delta-u32、6 shuffle16） |
| `malformed.json` | 畸形 body 与期望错误类别 |
| `policy.json` | 每条输入在 0（未知带宽）和 1.0 Gbps 下，版本 2 Context 选出的码 |

`policy.json` 由 Go 侧生成，Rust 和 Go 的测试都要求自己的版本 2 Context 复现这些码；
任何一侧的分类、冻结表或变换顺序漂移都会被抓到。wire 向量仍只要求“能解码对方 body”。

## 重新生成

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File compact\scripts\refresh-vectors.ps1
```

脚本对 `v1/` 和 `v2/` 依次跑 Rust 生成 `inputs.json`、`rust-encodings.json`、
`malformed.json`，再跑 Go 生成 `go-encodings.json`（v2 还会生成 `policy.json`）。
重新生成后必须同时跑两侧测试：`cargo test --features bench` 和 `go test ./...`。

## 什么时候需要更新

- 新增压缩码或修改 body 布局：提升目录版本，例如新建 `v2/`，不要原地改 `v1/`；
- 只调整策略阈值：不需要更新向量，策略由单元测试固定；
- 只调整 zstd 级别：需要更新 `rust-encodings.json` 和 `go-encodings.json`，
  `inputs.json` 和 `malformed.json` 通常不变。
