# 一致性向量

`compact/vectors/v1/` 和 `compact/vectors/v2/` 下的文件固定 wire format，并证明 Rust 和 Go 能解码对方生成的 body。

## 公共文件

每个版本目录都有：

| 文件 | 生成方 | 内容 |
| --- | --- | --- |
| `inputs.json` | Rust `compact-vectors` | 18 条输入的名称、类别、长度、base64 字节、SHA-256 |
| `rust-encodings.json` | Rust `compact-vectors` | 每条非空输入在各候选码下编码成功的 body、压缩码、明文 SHA-256 |
| `go-encodings.json` | Go `cmd/compact-vectors` | 同名字段，由 Go 编码器生成 |
| `malformed.json` | Rust `compact-vectors` | 6 条畸形 body、期望长度、期望错误类别 |

`inputs.json` 是两侧共同的输入来源。`rust-encodings.json` 和 `go-encodings.json`
使用同一套字段，因此 Rust 测试可以解码 Go 的 body，Go 测试可以解码 Rust 的 body。
编码字节不要求两侧相同：zstd 的不同实现会产出不同的合法流，测试只校验解码后明文
字节和 SHA-256 一致。

### v1

v1 编码向量覆盖候选码 `0/1/2/3/255`；其中 `3` 只用于验证通用编码器和解码器，版本 1
的解码入口（Go `Context` / Rust `CompactSession`）会拒绝它。v1 的版本码集是 `0/1/2/255`。

### v2

v2 在所有文件上多一个 `policy.json`：

| 文件 | 内容 |
| --- | --- |
| `inputs.json` | 与 v1 相同的 18 条输入 |
| `rust-encodings.json` / `go-encodings.json` | 每条非空输入在各候选码下的 body，码集为 `0/1/2/3/5/6/255`，含 `5` delta-u32 和 `6` shuffle16 |
| `malformed.json` | 畸形 body 与期望错误类别 |
| `policy.json` | 每条输入在 0（未知带宽）和 1.0 Gbps 下，版本 2 编码入口选出的码 |

版本 2 的允许码集是 `0/1/2/3/5/6/255`；`4` 是已删除实现留下的空号，不在码集内，
不得重新分配，两侧测试都断言版本 2 解码入口会拒绝 `4`。

`policy.json` 由 Rust `compact-vectors` 和 Go `cmd/compact-vectors` 都会写出；刷新
脚本最后运行 Go 侧，因此脚本刷新后的文件是 Go 侧输出。Rust 和 Go 的测试都要求自己
的版本 2 编码入口复现这些码，分类、冻结表或变换顺序漂移都会被抓到。wire 向量仍
只要求“能解码对方 body”。

## 测试怎么用

- Rust：`compact/rust/tests/vectors.rs`，运行 `cargo test --features bench`；
- Go：`compact/go/codec_test.go` 测 v1，`compact/go/v2_vectors_test.go` 测 v2，运行
  `go test ./...`。

覆盖内容：

- 所有输入的长度和哈希；
- 两个方向的所有编码都能解码，版本 2 解码入口接受全部 v2 码，版本 1 解码入口
  拒绝 `3/5/6`；
- 畸形输入的失败类别一致。

## 重新生成

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File compact\scripts\refresh-vectors.ps1
```

脚本对 `v1/` 和 `v2/` 依次运行：Rust 生成 `inputs.json`、`rust-encodings.json`、
`malformed.json`（v2 还写 `policy.json`），Go 生成 `go-encodings.json`（v2 还写
`policy.json` 并覆盖 Rust 的那份）。重新生成后要同时跑两侧测试：
`cargo test --features bench` 和 `go test ./...`。

## 什么时候需要更新

- 新增压缩码或修改 body 布局：按新的 compact 版本新建向量目录，不要原地改 `v1/` 或
  `v2/`；保留码 `4` 不得重新分配；
- 只调整基准档位阈值：不需要更新向量，由两侧 `select` / `Select` 单元测试覆盖；
- 版本 2/3 的冻结静态表或选码需要变更：新建向量目录并按新版本处理，不原地改
  `compact/vectors/v2/policy.json`；
- 只调整 zstd 级别：需要重生成 `rust-encodings.json`、`go-encodings.json` 和 v2 的
  `policy.json`；`malformed.json` 的 `zstd-trailing` 夹具也由编码器生成，需同步刷新；
  `inputs.json` 不变。
