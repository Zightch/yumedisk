# compact

YumeDisk 数据面压缩子项目：wire format、编码与解码、选择策略，以及独立的点对点基准座子。

## 定位

`compact` 只处理内存里的载荷：输入一段字节，输出压缩码和 body，或者反过来。
它不打开连接、不读配置、不写日志，也不依赖 `network-core` 或 server。

三层职责：

| 层 | 位置 | 职责 |
| --- | --- | --- |
| version | `rust/src/version.rs`、`go/version.go` | compact 版本集、选择算法和按版本的 `Context` |
| wire | `rust/src/wire.rs`、`go/wire.go` | 压缩码、长度上限、分块常量 |
| codec | `rust/src/codec/`、`go/codec.go` | 编码、解码、长度校验、分块解析 |
| policy | `rust/src/policy/`、`go/policy.go` | 载荷分类与压缩码选择 |
| bench | `rust/src/bench/`、`go/cmd/compact-bench/` | 语料、矩阵测量、链路时间模型、报告 |

生产侧只接 version、codec 和 policy；bench 不进入生产依赖。

## 版本与代码归属

- `0` raw / `255` solid 全局固定；`1..254` 由每个 compact 版本各自维护。
- 版本 `0` 是端点原生的 raw/solid，不放进 compact。
- 版本 `1` 的按长度试 zstd、收益线和 solid/raw 兜底只在 `CompactContext` 里；`server` 和 `network-core` 不再保留第二份规则。
- 版本 `2` 是 cache 关的套件：冻结静态表（`payload|feature|size`，三列带宽 +
  兜底列）加 9 个特征档；表窗口/音频窗口优先 `5` delta-u32 / `6` shuffle16，
  其余按表选码；带 4 KiB 高带宽 raw 逃生口。版本 `2` 已冻结，见
  `vectors/v2` 和 `docs/policy.md`。
- 版本 `3` 是 cache 开的套件：与 v2 同表、同特征、同变换，不做 4 KiB raw
  逃生口（发送单元是 32 KiB 缓存块）；接收端接受与 v2 相同的码集。
  后续用 cache 开语料单独调表，不影响 v2。
- 客户端按挂载 cache 档决定广告集：cache 关 `{0,1,2}`、cache 开
  `{0,1,2,3}`；服务端能力集是 `{0,1,2,3}`，不感知缓存档。

## 为什么同时有 Rust 和 Go

`network-core` 是 Rust，`server` 是 Go。让 Go 通过 cgo 调 Rust 会给服务端构建和交叉编译
增加 C 工具链依赖，因此这里保留两套实现：

- 共用同一份 [`docs/wire-format.md`](docs/wire-format.md)；
- 共用同一份 [`vectors/v1/`](vectors/README.md) 一致性向量；
- Rust 和 Go 都能解码对方生成的 body，测试同时覆盖两个方向；
- 策略规则保持逐条一致，并由相同的分类和分档测试固定。

两套实现不是两个格式。格式只有一个，实现有两个。

## 目录

```text
compact/
  rust/                 # crate `compact`，network-core 按 path 依赖
    src/codec/          # raw / zstd / chunked-flate / solid-byte
    src/policy/         # 分类、档位与在线策略
    src/bench/          # 语料、矩阵、链路模型、回放、报告
    src/bin/            # compact-bench、compact-vectors
    tests/              # 往返、边界、畸形输入、一致性向量
  go/                   # module `yumedisk/compact`，server 按 replace 依赖
    adaptive.go         # 带宽估计与发送端在线策略
    cmd/compact-bench/  # 读取 Rust 生成的语料，输出 Go 侧测量
    cmd/compact-vectors/# 生成 Go 侧编码向量
    cmd/corpus-extract/ # 从镜像切窗口，写 manifest
    cmd/corpus-measure/ # 测每个窗口的编码长度和耗时，写 19 列 TSV
    cmd/corpus-reclass/ # 按当前分类规则重写 TSV 的 payload_class 和 feature
    cmd/policy-replay/  # 静态表、B*、在线策略、策略后悔和 trace 回放
    cmd/table-freeze/   # 从 TSV 生成两侧的冻结静态表常量
    cmd/corpus-transform/ # 量 delta-u32 / delta-u16 / shuffle16 后的编码长度和耗时
  vectors/v1/           # inputs、两侧 encodings、畸形输入
  docs/                 # wire format、策略、基准、接入
  scripts/              # 向量刷新脚本
```

## 快速开始

Rust 侧：

```bash
cd compact/rust
cargo test --features bench
cargo run --release --features bench --bin compact-bench -- run --out target/report.json
```

`run` 会生成默认语料、跑完整候选矩阵、计算策略与 oracle 的差距，并把回放结果写进
同一份 JSON。默认参数是 warmup 3 次、每轮 10 次、3 轮；调整见
[`docs/benchmark.md`](docs/benchmark.md)。

Go 侧：

```bash
cd compact/go
go test ./...
go run ./cmd/compact-bench --corpus ../rust/target/corpus --out ../rust/target/go-report.json
go run ./cmd/policy-replay -tsv <TSV> -holdout 0.5 -out report.tsv
go run ./cmd/policy-replay -tsv <TSV> -holdout 0.5 -online -scenario bstep -b1 1 -b2 0.02 -out online.tsv
go run ./cmd/policy-replay -tsv <TSV> -holdout 0.5 -trace workload-trace.tsv -out trace-report.tsv
```

Go runner 读取同一份语料目录。语料由 Rust 侧写出：

```bash
cd compact/rust
cargo run --release --features bench --bin compact-bench -- corpus --out target/corpus
```

## 当前压缩码

| code | 名称 | body |
| ---: | --- | --- |
| 0 | raw | 原始字节 |
| 1 | zstd-1 | 一个 zstd 帧，level 1 |
| 2 | zstd-3 | 一个 zstd 帧，level 3 |
| 3 | zstd-high | 一个 zstd 帧，level 10 |
| 4 | chunked-flate | 分块 raw deflate，块大小写在 body 头 |
| 255 | solid-byte | 一个字节，解码时按期望长度展开 |

`0`、`1`、`2`、`255` 与现有协议一致。`3`、`4` 是本子项目新增的码，只有在客户端和
服务端都升级解码能力之后才允许发送。字节布局和校验规则见
[`docs/wire-format.md`](docs/wire-format.md)。

## 基准座子看什么

座子不跑真实网络，用时间模型代替：

```text
单请求延迟 = 编码 + wire_bytes / 带宽 + RTT + 解码
```

每条（类别、长度、候选）都会输出：

- wire 字节和压缩率；
- 编码、解码的中位数与 p95；
- 盈亏平衡带宽 `B* = 省下的比特 / 编解码时间`；
- 是否达到现有协议的最小收益（64 B 或 5%）。

汇总层再输出每个档位、每条链路上的策略开销、oracle 开销、时间后悔值和字节后悔值。
回放层用固定场景计算吞吐，并区分逻辑字节与网络载荷字节，`cache=on` 的 4 KiB 读放大
会直接反映在 wire 总量里。细节见 [`docs/benchmark.md`](docs/benchmark.md)。

## 接入方式

`network-core` 已按 path 依赖 `compact`，目前只用 `BandwidthEstimator` 写 `bandwidth_kbps` 诊断；编解码替换和策略接线仍未接。模块稳定后：

- `windows/network-core` 的 `io_driver` 已接带宽估计，编解码函数仍在 `protocol_client/io.rs` 里；
- `server/go.mod` 增加 `require yumedisk/compact v0.0.0` 和
  `replace yumedisk/compact => ../compact/go`，替换 `internal/proto/compression.go`
  里的编解码函数；
- 每连接或每 worker 持有一个 `CodecContext` / `Encoder`，不要在每次请求里重新创建；
- 解码错误映射为现有的 `InvalidBody`。

具体步骤和新码的上线顺序见 [`docs/integration.md`](docs/integration.md)。

## 非目标

- 不做通用压缩库，不提供流式接口，单次载荷上限由协议决定；
- 不替代 TCP、拥塞控制、重传和 TLS；
- 不把策略选择塞进 codec；
- 不在座子里模拟真实丢包和拥塞窗口，这部分只用少量端到端检查。

## 当前状态

- wire format v1、Rust 与 Go 编解码、策略、矩阵与回放座子、语料测量、静态表回放和两侧在线策略已经可用；
- 新压缩码还没有接入生产协议；
- `ZSTD_HIGH_LEVEL`、分块大小和策略阈值是第一版取值，最终以基线报告为准。

## 文档

- [wire format](docs/wire-format.md)
- [选择策略](docs/policy.md)
- [基准座子](docs/benchmark.md)
- [接入方式](docs/integration.md)
- [一致性向量](vectors/README.md)
