# 选择策略

无状态的 `select` 只回答“先试哪个压缩码”。编码后没有达到最小收益时回退到 raw。

发送端另有 `RegionPolicy`。它按盘记住 1 MiB LBA 区域的试压缩结果，不改变 wire format，
解码端不读它。Rust 和 Go 的 `select` 仍然一致。`RegionPolicy` 不要求两侧选出同一个码，
因为两边的编码器不同；测试要求同一段历史得到同一个选择。

## 输入

```text
select:        payload 字节 + 长度 + 档位
RegionPolicy:  上面三项 + 载荷起始偏移 + 这张盘上的历史
```

`select` 不读取链路参数，也不维护历史。同样的输入和档位必须得到同样的压缩码。
`RegionPolicy` 也不读链路参数。级别反馈留到有发送队列信号之后。

## 档位

| 档位 | 用途 | 取向 |
| --- | --- | --- |
| `cpu` | 本机、高带宽、CPU 紧张 | 少压缩，优先 zstd-1 |
| `balanced` | 默认 | 中长载荷用 zstd-3，大载荷用分块 flate |
| `network` | 高延迟、按流量计费、上行受限 | 更早切到分块 flate |

档位是配置项，不是运行时自动探测结果。自动选择需要可靠的链路测量，当前不做。

## 载荷分类

solid 检测扫描整段输入，其余分类最多读取 4096 个等距采样字节：

1. 空输入 → `empty`。
2. 全字节相同 → `solid-byte`。
3. 采样中零字节占比 `>= 70%` → `sparse`。
4. 零字节占比 `>= 20%` → `structured`。
5. 不同字节数 `<= 64` 且可打印字符占比 `>= 80%` → `text`。
6. 不同字节数 `>= 200` 且零字节占比 `< 5%` → 再用 1 KiB 采样的特征判断：
   - 16 位差熵 `< 13 bit`、字节熵 `< 7 bit`、32 位重复率 `>= 3%` 或
     表项得分 `>= 30%` 之一成立 → `structured`；
   - 否则 → `incompressible`。
7. 可打印字符占比 `>= 80%` → `text`。
8. 其余 → `structured`。

可打印字符包括 `0x21..0x7E`、空格、`\r`、`\n`、`\t`。

第 6 条的四个特征只从最多 1 KiB 的对齐采样上算，公式见
`go/features.go` 和 `rust/src/policy/features.rs`：

- 字节熵：采样字节的一阶熵；
- 16 位差熵：相邻 16 位字差值高、低字节熵之和，平滑 PCM 和递增表项低，
  JPEG/PNG/已压缩数据接近 16；
- 重复率：32 位字在 128 槽直接映射表里命中的比例；
- 表项得分：相邻 32 位字差值落在 ±4096 内的比例。

这一刀把 PCM、字体和部分机器码从 `incompressible` 里分出来；它们此前会被
`select` 直接跳过。JPEG/PNG/已压缩数据仍然判 `incompressible`。

分类之外还有一个**特征档**，只用于给成本表和回放分桶，不参与 `select`。
按固定优先级取值：

| 特征档 | 判据 |
| --- | --- |
| `table-hot` / `table-cold` | 表项得分 ≥ 30%，再按字节熵 ≥ 6.0 bit 分 |
| `audio-low` / `audio-high` | 差熵 < 9 bit / < 13 bit |
| `repeat-high` / `repeat-low` | 重复率 ≥ 10% / ≥ 3% |
| `dense-vhot` / `dense-hot` / `dense-cold` | 字节熵 ≥ 7.7 / ≥ 7.4 / 其余 |

### 冻结静态表

`cmd/table-freeze` 从测量 TSV 生成两侧的常量表：

- `go/static_table.go` 和 `rust/src/policy/static_table.rs`，生成后不再修改；
  Go 侧保留 GO/RUST 两张表（`StaticCodeRust` 用于跨侧复算），Rust 侧没有对应入口，
  只生成 `STATIC_TABLE_RUST`；
- 桶键是 `payload|feature|size`，每侧 49 桶；每桶有三个带宽列
  （1 Gbps / 100 Mbps / 20 Mbps）加一个最小最大后悔兜底码；
- 运行时由 `StaticCode`（Go）和 `static_code`（Rust）查表：
  长度按 ≤ 8 KiB / ≤ 32 KiB / 其余映射到 4096 / 32768 / 61440 行；
  `B_hat ≥ 0.3162 Gbps` 用第一列，`≥ 0.0447` 用第二列，否则用第三列；
  `B_hat` 未知用兜底码，未知桶返回 raw。

解码耗时按 1 ns/byte 估值。表生成后不再修改。

### 版本 2 的选码（已冻结）

`CompactContext` 的版本 2 用冻结表加特征档：

1. 空载荷发 raw，全同字节发 solid-byte；
2. 高带宽链路的 4 KiB 逃生口：`gbps >= 0.3162` 且长度 `<= 8192` 时直接发 raw，
   把压缩留给 32/60 KiB 块；阈值与冻结表 1 Gbps 列的边界一致；
3. 用 `Classify` 和 `ClassifyFeature` 得到 `payload|feature`，按长度查冻结表，
   用发送端的 `gbps` 选列；未知带宽用最小最大后悔兜底列；
4. 特征档是 `table-*` 时先试 `5` delta-u32 + zstd-1，是 `audio-*` 时先试
   `6` shuffle16 + zstd-1；**变换先于 raw 兜底**（表选的 raw 不代表变换不划算），
   变换不过收益线再回退到表码；
5. 表码是 raw 就直接 raw；否则编码，不过收益线时发 raw。

`gbps` 的唯一来源是发送端的“已交付字节速率”20 秒滑动窗口最大值（服务端读
`tcpi_bytes_acked`，客户端读 `TCP_INFO_v0.BytesOut`）；busy-time 只做诊断。

版本 1 的行为不变；版本 2 接受 `0/1/2/3/5/6/255`，拒绝 `4`。`vectors/v2`
固定了码表、畸形输入和选码结果，版本 2 从这里开始冻结。

### 版本 3 的选码（cache 开）

版本 3 目前与版本 2 同表、同特征、同变换，唯一差别是不做 4 KiB 高带宽 raw
逃生口：cache 开的发送单元是 32 KiB 缓存块，逃生口本来也不适用。版本 3 有独立
的 `encode_v3` 入口，后续用 cache 开语料调整表或策略时不影响已冻结的 v2；
接收端接受的码集与 v2 相同。

`gbps` 的来源对两个版本一致：发送端“已交付字节速率”的 20 秒滑动窗口最大值。

分类只用于选择，不改变 wire format。分类错误最多让策略选到不合适的码，随后仍会经过
收益回退和 oracle 对比。

## 分档

`empty` 和 `incompressible` 在所有档位都选 raw；`solid-byte` 选 solid-byte。
其余类别按长度选择：

| 条件 | cpu | balanced | network |
| --- | --- | --- | --- |
| `1..=1023` | raw | raw | raw |
| `1024..=4095` | zstd-1 | zstd-1 | zstd-1 |
| `sparse`，`>= 4096` | zstd-1 | zstd-high | zstd-high |
| `structured`，`4096..=32767` | zstd-1 | zstd-3 | zstd-3 |
| `structured`，`>= 32768` | zstd-1 | zstd-3 | zstd-high |
| `text`，`>= 4096` | zstd-1 | zstd-3 | zstd-3 |

`chunked-flate` 已经实现并进入座子矩阵，但默认策略不选它。当前实现使用
`Compression::best`，60 KiB 结构化载荷的编码时间是 zstd 的几十倍；在 5 Mbps 链路上
省下的传输时间也常常不足以抵消这部分 CPU。下一步先在座子里比较 4/6/9 级 flate，
再决定是否把它加入分档。

## 收益回退

除 raw 和 solid-byte 外，编码结果必须满足：

```text
raw_len - encoded_len >= max(64, ceil(raw_len * 5 / 100))
```

不满足时发送 raw。这个规则与现有客户端和服务端一致，保证小载荷不会因为压缩头反而变大。

## 阈值从哪来

上表是 v1 的初始取值，来自现有实现和草案，不是最终结论。`compact-bench` 的输出提供：

- 每个候选的 wire 字节、编码和解码时间；
- 盈亏平衡带宽 `B*`；
- 当前策略相对 oracle 的时间后悔值和字节后悔值。

调整阈值时先跑基线，再改 `rust/src/policy/` 和 `policy.go`，最后用
`--baseline` 确认没有整体回退。两侧的 `select` 测试和一致性向量必须同时通过。

## 首轮基线观察

2026-10-24 在本机 release 构建上跑默认语料，有三条结论直接影响了上面的分档：

- `bitmap` 这类 sparse 载荷用 zstd-high 明显更好：32 KiB 时 zstd-3 输出 486 B、
  编码约 21 µs，zstd-high 输出 42 B、编码约 9 µs。平衡档和网络档因此对 sparse
  固定选 zstd-high。
- chunked-flate 使用 `Compression::best` 时编码成本过高：60 KiB counter 从
  zstd-3 的 36.5 KiB 降到 21.5 KiB，但编码从约 0.1 ms 涨到约 4.4 ms。
  dirent 同样属于 structured，chunked-flate 反而更大。当前没有便宜的特征能区分
  counter 和 dirent，所以默认策略不选 chunked-flate。
- `text` 在 60 KiB 时 zstd-3 是 949 B，zstd-high 是 1069 B；`json` 在 60 KiB 时
  zstd-1 是 2317 B，zstd-3 是 2788 B。两类目前都归到 text，下一步应按内容再分，
  而不是继续提高 zstd 级别。

这些数字来自合成语料，只用于比较候选和方向，不代表线上绝对值。

## 区域试压缩

`select` 把判为 `incompressible` 的载荷直接发 raw。特征规则已经能分出 PCM、
字体和部分机器码，但仍可能有漏网的窗口。`RegionPolicy` 只补这一刀：

- 空载荷和短于 1 KiB 的载荷维持原样，不记入区域。
- 全同字节仍发 solid-byte，并清掉该区域的退避。
- 其余沿用 `select`。被判成不可压、且长度至少 1 KiB 时，改为试 zstd-1，不升到
  zstd-3 或 zstd-high。
- `encode` 闭包最多调用一次。收益够就发这次的码，并清掉退避。
- 收益不够，且窗口不像分配表：跳过接下来 1、2、4… 次试压缩，上限 128，然后
  再试一次。一次成功就清零。
- 相邻 little-endian `u32` 的差分有一半以上相同（密集 FAT 链）时，失败不进入退避。
  这种窗口即使落在已经退避的区域里，也照样试。klauspost 的 level 1 和 level 3
  过不了这条链的收益线，level 10 可以；把“试失败”记成“这个区域别再压”会漏掉它。

区域按载荷起始偏移除以 1 MiB。跨两张盘不要共用一个 `RegionPolicy`。
这还没有接到 `network-core` 或 server。server 现在仍按长度试 zstd-1 或 zstd-3。
