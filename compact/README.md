# compact

`compact` 是 YumeDisk 数据面压缩子项目：Rust 与 Go 两套实现共用同一份 wire format、
编解码和选择策略。它只处理内存里的字节，不打开连接、不读配置、不写日志，也不依赖
`network-core` 或 server。

版本、压缩码、接入策略和当前状态的完整说明放在
[`docs/projects/compact/README.md`](../docs/projects/compact/README.md)；本文件只保留
总览、构建入口和文档索引。

## 构建

Rust 侧：

```bash
cd compact/rust
cargo test --features bench
cargo run --release --features bench --bin compact-bench -- run --out target/report.json
```

Go 侧：

```bash
cd compact/go
go test ./...
go run ./cmd/compact-bench --corpus ../rust/target/corpus --out ../rust/target/go-report.json
```

## 目录

```text
compact/
  rust/       # crate `compact`，network-core 按 path 依赖
  go/         # module `yumedisk/compact`，server 按 replace 依赖
  vectors/    # Rust 与 Go 的一致性向量
  corpus/     # 语料清单、测量 TSV 与 manifest 哈希
  docs/       # wire format、策略、基准、接入
  scripts/    # 向量刷新脚本
```

## 文档索引

- [wire format](docs/wire-format.md)
- [选择策略](docs/policy.md)
- [基准座子](docs/benchmark.md)
- [接入方式](docs/integration.md)
- [一致性向量](vectors/README.md)
- [语料与测量数据](corpus/README.md)
- [项目说明](../docs/projects/compact/README.md)
