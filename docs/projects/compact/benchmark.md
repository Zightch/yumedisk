# 基准座子

座子直接调用 codec 和 policy，不启动 server、不建连接、不访问磁盘介质。它回答三个问题：

1. 每个候选在每类载荷上压缩到多少字节，编码和解码各花多少时间；
2. 当前档位策略相对“每题都选最优候选”的 oracle 差多少；
3. 在给定链路和请求分布下，策略的 wire 字节和吞吐是多少。

## 语料

默认语料是 10 个类别 × 8 个长度，共 80 条，全部由确定性生成器产生：

| 类别 | 形态 |
| --- | --- |
| `zero` | 全零 |
| `solid` | 全 `0x5A` |
| `counter` | 递增 `u32` 小端，类似 FAT 表 |
| `bitmap` | 大部分 `0xFF`，周期性零段 |
| `dirent` | 32 字节目录项，名称、簇号、大小、时间 |
| `text` | 重复日志行 |
| `json` | 重复 JSON 记录 |
| `random` | xorshift64 随机字节 |
| `compressed` | zstd 帧头和块头后接随机字节，模拟已压缩数据 |
| `sparse-mixed` | 大部分为零，每 128 字节夹 8 字节随机 |

长度集合：512、1024、2048、4096、8192、16384、32768、61440。最后一个是 64 KiB
协议块内的 60 KiB 载荷。

`compact-bench corpus --out <dir>` 把语料写成 `<class>-<size>.bin`，Go runner 读取
同一份文件，保证两侧测的是同一批字节。实际抓包样本可以按同样命名放进目录，
用 `--corpus-dir` 替换默认语料。

## 候选

| 候选 | 压缩码 | 说明 |
| --- | ---: | --- |
| raw | 0 | 直接复制 |
| zstd-1 | 1 | level 1 |
| zstd-3 | 2 | level 3 |
| zstd-high | 3 | level 10 |
| solid-byte | 255 | 仅全同字节载荷可用 |

压缩码 `4` 原为 `chunked-flate`，编解码实现已删除，保留空号；对应候选不再参与基准。

每个候选先 warmup，再按 `runs × iters` 计时。小于 4 KiB 的载荷按 16 次一批计时，
减少时钟开销占比。编解码器在整轮矩阵中复用，避免把初始化成本算进每次请求。

## 指标

单条候选的不可表示情况写入 `representable = false`；可表示时输出：

- `wire_bytes`、`ratio = wire_bytes / raw_len`；
- `encode_ns`、`decode_ns`：中位数、p95、均值；
- `meets_floor`：压缩候选是否达到 64 B / 5% 的收益要求（raw/solid-byte 恒为 true）；
- `break_even_bps`：盈亏平衡带宽（仅压缩候选且 `wire_bytes < raw_len` 时给出）。

盈亏平衡带宽：

```text
B* = (raw_bytes - wire_bytes) * 8 * 1e9 / (encode_ns + decode_ns)
```

链路带宽高于 `B*` 时，压缩省下的传输时间不足以抵消编解码时间。`B*` 对链路不敏感，
可以直接用来判断一条链路是否值得压缩。

策略汇总按档位和链路输出，使用 `Profile` 与 `select`（Go 为 `Select`，独立于生产版本
选码的档位模型）：

- `policy_ratio`、`oracle_ratio`：字节加权压缩率；
- `byte_regret = (policy_wire - oracle_wire) / oracle_wire`；
- `time_regret = (policy_cost - oracle_cost) / oracle_cost`；
- `fallbacks`：选中候选没有达到收益阈值或不可表示、被回退到 raw 的次数；
- `selections`：实际发出的候选分布。

oracle 用固定的每字节成本估计加传输时间选候选，报告成本仍使用所选候选的实测中位数；
这样 `byte_regret` 在不同机器和运行之间保持一致。它用来衡量档位策略本身，而不是
线上最优。

## 链路模型

```text
单请求延迟 = encode_ns + wire_bytes * 8 / bandwidth + rtt + decode_ns
```

默认链路：

| 名称 | 带宽 | RTT |
| --- | ---: | ---: |
| `lan` | 1 Gbps | 0.2 ms |
| `broadband` | 100 Mbps | 20 ms |
| `mobile` | 20 Mbps | 50 ms |
| `poor` | 5 Mbps | 120 ms |

模型不做 TCP 分段、延迟 ACK、丢包重传和拥塞窗口。压缩改变的是字节数，用模型模拟
丢包行为容易得出错误结论。需要验证这些因素时，用 3 到 4 个端到端场景单独检查。

## 回放

内置场景：

| 场景 | 载荷 | 逻辑大小 | 次数 | 并发 |
| --- | --- | ---: | ---: | ---: |
| `random-4k-cache-off` | random 4 KiB | 4 KiB | 20000 | 8 |
| `random-4k-cache-32k` | random 32 KiB | 4 KiB | 20000 | 8 |
| `sequential-1m` | counter 60 KiB | 60 KiB | 200 | 4 |
| `metadata-4k` | dirent 4 KiB | 4 KiB | 5000 | 8 |
| `mixed-fs` | 多类别混合 | 混合 | 混合 | 8 |

`random-4k-cache-32k` 表示 `cache=on` 时 4 KiB 逻辑读放大成 32 KiB 网络读。回放分别
累计逻辑字节和 wire 字节，因此压缩率不会被读放大掩盖。

回放时间模型：

```text
total = max(总 CPU, 总 wire 时间) + RTT * ceil(请求数 / 并发)
```

它是吞吐上界近似，不模拟单连接窗口和排队。

## 命令

`compact-bench` 的全部参数：

```text
compact-bench run [--out <report.json>] [--baseline <baseline.json>]
                  [--tolerance <ratio>] [--compare-timing]
                  [--warmup <n>] [--iters <n>] [--runs <n>]
                  [--links <lan,broadband,mobile,poor>] [--corpus-dir <dir>]
compact-bench corpus --out <dir>
```

`run` 的默认值是 `--tolerance 0.02`、`--warmup 3`、`--iters 10`、`--runs 3`，
`--links` 默认四组链路全跑；`--out` 省略时把报告打印到 stdout；`--corpus-dir` 省略时
使用内置 80 条语料。

```bash
cd compact/rust

# 全量矩阵 + 策略汇总 + 回放
cargo run --release --features bench --bin compact-bench -- run --out target/report.json

# 与基线比较 wire 字节，回退超过 2% 时退出码为 2
cargo run --release --features bench --bin compact-bench -- run \
  --out target/report.json --baseline target/baseline.json --tolerance 0.02

# 同时比较耗时；计时噪声较大，需要提高容差和采样次数
cargo run --release --features bench --bin compact-bench -- run \
  --out target/report.json --baseline target/baseline.json \
  --compare-timing --tolerance 0.10 --iters 50 --runs 5

# 只跑部分链路
cargo run --release --features bench --bin compact-bench -- run --links broadband,poor

# 写语料给 Go runner
cargo run --release --features bench --bin compact-bench -- corpus --out target/corpus
```

Go runner 的 `--corpus` 必填，`--out` 省略时打印到 stdout，`--warmup`、`--iters`、
`--runs` 默认同样是 3、10、3：

```bash
cd compact/go
go run ./cmd/compact-bench --corpus ../rust/target/corpus --out ../rust/target/go-report.json
```

Go 报告使用 `"language": "go"`，候选行字段与 Rust 报告同名，但不包含
`break_even_bps`、策略汇总和回放。比较两侧时看同一 `class/size/candidate` 的
`wire_bytes` 和 `encode_ns`。

## 基线

基线就是一份普通报告。改动 codec 或策略后：

1. 用相同参数重新跑；
2. 加 `--baseline` 比较；
3. 只接受解释得清的回退，否则调整实现或阈值。

默认比较范围只有确定性的部分：

- 每条候选的 `wire_bytes`（相对变化超过 `tolerance` 判为回退）；
- 基线中可表示、当前不可表示的候选直接判为回退；
- 每个档位和链路的 `byte_regret`（绝对值比基线高出超过 `tolerance` 判为回退）。

默认容差 2%。重复的 `class/size` 按语料顺序配对比较。这些项只由压缩结果决定，同一份
代码和语料在不同机器、不同运行之间结果一致，适合作为日常检查。

`--compare-timing` 打开后才比较 `encode_ns.median_ns`、`decode_ns.median_ns` 和
`time_regret`。耗时受 CPU 频率、调度和后台负载影响，建议同时提高 `--iters`、
`--runs` 和容差；中位数低于 2 µs 的候选仍然跳过，避免计时噪声造成误报。

报告 schema 与生成字段见 `compact/rust/src/bench/report.rs`，基线比较在
`compact/rust/src/bench/report/compare.rs`；Go 报告字段在
`compact/go/cmd/compact-bench/main.go`。`schema` 变化时旧基线自动判为不兼容。

## 覆盖不到的部分

- TCP 分段、延迟 ACK、丢包重传和拥塞窗口；
- 实际磁盘的读放大和请求混合比例；
- GC、线程调度和锁竞争；
- TLS 和传输层开销。

这些用少量端到端检查补充，不进入日常阈值迭代。
