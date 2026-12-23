# Compact

`compact/` 是 YumeDisk 的数据面压缩子项目：Rust 与 Go 两套实现遵守同一份 wire format
和码表，共用分类与选码规则及测试向量（版本 2/3 的冻结静态表按侧生成），并配有点对点
基准座子。它只处理内存里的字节，不打开连接、不读配置、不写日志，也不依赖
`network-core` 或 `server`。

`server` 直接依赖 Go 实现；Rust 侧由应用持有 `CompactSession` 句柄，通过共享适配器
实现 `network-core` 的编解码端口。

## 当前范围

- 压缩码：raw、zstd-1、zstd-3、zstd-high、delta-u32、shuffle16、solid-byte；
  chunked-flate 的实现已从编解码路径和 `compact-bench` 候选删除，wire code `4` 保留
  未使用，所有版本的解码器都拒绝它；
- 版本：`0` raw/solid；`1` 按长度试 zstd；`2` cache 关的冻结静态表；`3` cache 开的
  静态表套件（与版本 2 同表、同码集，不做版本 2 的 `<= 8192` 高带宽 raw 逃生口）；
- 客户端 `CompactSession` 按缓存的 cache/压缩开关给出广告集：压缩关 `{0}`；压缩开且
  cache 关 `{0,1,2}`；压缩开且 cache 开 `{0,1,2,3}`。服务端压缩开时能力集是
  `{0,1,2,3}`，压缩关时是 `{0}`，不区分缓存档；
- 座子：语料矩阵、链路时间模型、策略与 oracle 对比、固定场景回放；
- 一致性：Rust 和 Go 共用 `compact/vectors/v1/` 与 `compact/vectors/v2/`，双向解码和
  v2 选码由两侧测试覆盖。

## 文档

- [wire format](./wire-format.md)：压缩码、body 布局、校验规则和版本码表。
- [选择策略](./policy.md)：载荷分类、特征档、档位分档、版本选码、收益回退和阈值来源。
- [基准座子](./benchmark.md)：语料、候选、指标、链路模型、回放和基线比较。
- [接入方式](./integration.md)：network-core 与 server 的依赖、调用点、错误映射和版本协商流程。
- [一致性向量](./vectors.md)：Rust 与 Go 交叉解码的 v1/v2 输入和生成方式。
- [语料与测量数据](./corpus.md)：语料清单、测量 TSV、重跑和回放命令。

## 构建

Rust 侧：

```bash
cd compact/rust
cargo test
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
  rust/       # crate `compact`，由应用持有 CompactSession 句柄并适配后注入 network-core
  go/         # module `yumedisk/compact`，server 按 replace 依赖
  vectors/    # v1/v2 的一致性向量
  corpus/     # 测量 TSV（切片清单与 manifest 哈希见 [语料与测量数据](./corpus.md)）
  scripts/    # 向量刷新脚本
```

## 固定约定

- codec 只处理内存字节，不读配置、不建连接、不写日志；
- 策略只决定压缩码，收益回退由 codec 包装函数执行；
- 新压缩码必须先让收发双方具备解码能力，再开始发送；
- 版本 2 与 3 的解码码集相同；发送侧的差别是版本 2 的 `<= 8192` 高带宽 raw 逃生口。
  协商号 `2` / `3` 都保留，删除协商号属于协议升级；
- Go 侧 `server` 直接依赖同语言实现；Rust 侧版本 `0` 的 raw/solid 由 `network-core`
  本地处理，其余版本通过注入的编解码端口调用，`network-core` 不直接依赖 `compact`
  或 `cache`；两侧共用同一份格式和测试向量；
- 基准档位阈值调整先跑基线，再同步改 Go `Select` / Rust `select` 与测试，最后用
  `--baseline` 检查回退；版本 2/3 的冻结表不原地修改。
