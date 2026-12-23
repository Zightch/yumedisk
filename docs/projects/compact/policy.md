# 选择策略

无状态的 `Select`（Go）/`select`（Rust `bench` 模块）根据载荷类别、长度和档位给出压缩码；
调用方编码后没有达到最小收益时回退到 raw。它只用于基准汇总和语料测量，不在生产编码路径
上。生产编码按协商版本选择：版本 1 按长度选 zstd，版本 2/3 用冻结静态表和特征档；
Go `Context` 与 Rust `CompactSession` 都不持有链路历史或区域退缩状态。

## 输入

```text
select:  载荷类别 + 长度 + 档位（Go `SelectFor` / Rust `select_for` 先做分类）
encode:  载荷字节 + compact 版本 + 可选带宽估计
```

`select` 不读取链路参数，也不维护历史。同样的类别、长度和档位得到同样的压缩码。
Rust `CompactSession::encode(version, input, gbps)` 由应用传入可选的发送端带宽估计；
`None`、非正数以及 `NaN`/非有限值都按未知带宽处理，查表时使用最小最大后悔兜底列。
Go `Context.Encode(input)` 等价于 `EncodeAt(input, 0)`；`EncodeAt` 只把 `gbps <= 0` 当作
未知带宽，`NaN` 与 `+Inf` 会按数值比较落入某一列（`+Inf` 落 1 Gbps 列，`NaN` 落
20 Mbps 列），调用方不要把非有限值当作已知带宽传入。Go 服务端在借用上下文前处理空
输入和全同字节载荷，再调用 `EncodeMixedAt`；其他调用方使用 `EncodeAt`。

## 档位

档位是显式参数，只影响 `Select`/`select` 在基准汇总和语料测量中的选码，不参与生产
编码，也不做运行时自动探测。`cpu`、`balanced`、`network` 只影响按长度和载荷类别选择
zstd 码。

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

第 6 条的四个特征只从最多 1 KiB 的等距对齐采样上算（最多 512 个 16 位字、
256 个 32 位字），公式见 `compact/go/features.go` 和 `compact/rust/src/policy/features.rs`：

- 字节熵：采样字节的一阶熵；
- 16 位差熵：按采样顺序对 16 位字做差分，首个采样字以 `previous = 0` 计算出一个
  合成差值，因此熵的分母包含首样本；取差值高、低字节熵之和，平滑 PCM 和递增表项
  低，JPEG/PNG/已压缩数据接近 16；
- 重复率：32 位字在 128 槽直接映射表里命中的比例，分母是全部采样字；
- 表项得分：相邻 32 位字差值落在 ±4096 内的比例；首个采样字无前驱、不计命中，
  但仍包含在分母中。

这四个特征把 PCM、字体和部分机器码从 `incompressible` 分到 `structured`，让这些
窗口可以进入压缩；JPEG/PNG/已压缩数据仍判 `incompressible`，`Select` 直接选 raw。

粗分类决定 `Select` 的码和版本 2/3 的 payload 桶；特征档用于冻结静态表的桶键，并在
版本 2/3 编码时决定先试哪种变换（`table-*` 先试 `5`，`audio-*` 先试 `6`）。特征档按
固定优先级取值：

| 特征档 | 判据 |
| --- | --- |
| `table-hot` / `table-cold` | 表项得分 ≥ 30%，再按字节熵 ≥ 6.0 bit 分 |
| `audio-low` / `audio-high` | 差熵 < 9 bit / < 13 bit |
| `repeat-high` / `repeat-low` | 重复率 ≥ 10% / ≥ 3% |
| `dense-vhot` / `dense-hot` / `dense-cold` | 字节熵 ≥ 7.7 / ≥ 7.4 / 其余 |

### 冻结静态表

冻结常量在 `compact/go/static_table.go` 和 `compact/rust/src/policy/static_table.rs`。Go 的
`Context` 查 `staticTableGo`，并保留 `staticTableRust` 供跨侧复算（入口 `StaticCode` /
`StaticCodeRust`，定义在 `compact/go/static_table_lookup.go`）；Rust 侧只有本侧的
`STATIC_TABLE`，入口是 `static_code`。`cmd/table-freeze` 保留按 `payload|feature|size`
分桶计算桶码的逻辑；当前仓库的冻结表以 `static_table.go` 和 `static_table.rs` 中的常量为准，
表已冻结，不原地修改。

- 桶键是 `payload|feature|size`，每侧 49 桶；每桶有三个带宽列
  （1 Gbps / 100 Mbps / 20 Mbps）加一个最小最大后悔兜底码；
- 长度按 `<= 8 KiB` / `<= 32 KiB` / 其余映射到 `4096` / `32768` / `65536` 行；
- 已知带宽按 `B_hat >= 0.3162 Gbps` 用第一列，`>= 0.0447` 用第二列，否则用第三列；
- 未知带宽（Rust 侧 `None`、非正数、`NaN`/非有限值；Go 侧 `<= 0`）用兜底码；
  未知桶返回 raw。
- 解码耗时按 1 ns/byte 估值。

### 版本 2 的选码（已冻结）

版本 2 的编码用冻结表加特征档：

1. 空载荷发 raw，全同字节发 solid-byte；
2. 高带宽链路的 4 KiB 档逃生口：Rust 侧 `gbps` 为有限值且 `>= 0.3162`、Go 侧
   `gbps >= 0.3162`，长度 `<= 8192` 时直接发 raw，把压缩留给 32/64 KiB 块；阈值与
   冻结表 1 Gbps 列的边界一致。Rust 侧的 `NaN`/非有限带宽按未知处理，不触发逃生口；
   Go 侧的 `+Inf` 会触发逃生口；
3. 用 `Classify` 和 `ClassifyFeature` 得到 `payload|feature`，按长度查冻结表，
   用发送端的 `gbps` 选列；未知带宽走最小最大后悔兜底列；
4. 特征档是 `table-*` 时先试 `5` delta-u32 + zstd-1，是 `audio-*` 时先试
   `6` shuffle16 + zstd-1；**变换先于 raw 兜底**（表选的 raw 不代表变换不划算）。
   Rust 侧变换对齐不适用或未过收益线时回退到表码，其他编码器错误直接返回；Go 侧
   变换失败或未过收益线（`EncodeWithFallback` 返回 raw）时回退到表码；
5. 变换未采用时，表码是 raw 就直接 raw；否则编码，不过收益线时发 raw。Rust 侧表码
   编码遇到 `EncoderUnavailable` 等编码器错误直接返回；Go 侧表码编码失败或未过收益线
   时发 raw。

`gbps` 由调用方传入。Rust `network-core` 用本代连接累计收发字节和单调时钟估算，
未测量时传 `None`，不读取平台 TCP 计数器；Go `server` 在支持平台上按 100 ms 间隔
读取 TCP 已交付字节数（20 秒窗口最大值，读不到时为 0），通过
`request.BandwidthGbps` 传给 `Context.EncodeMixedAt`。

版本 1 的编码只按长度选码：小于 1024 B 发 raw，小于 4096 B 试 zstd-1，其余试
zstd-3；空载荷和全同字节按全局规则处理。统一码表为：版本 0 只接受 `0/255`，版本 1
接受 `0/1/2/255`，版本 2/3 接受 `0/1/2/3/5/6/255`；保留码 `4` 和未支持版本全部拒绝。
`compact/vectors/v2` 固定了码表、畸形输入和选码结果，作为版本 2 的冻结基线。

### 版本 3 的选码（cache 开）

版本 3 与版本 2 同表、同特征、同变换，唯一差别是不做版本 2 的 `<= 8192` 高带宽 raw
逃生口：cache 开的发送单元是 32 KiB 缓存块，逃生口本来也不适用。版本 3 使用独立的
版本号，后续调整其策略不影响已冻结的版本 2；接收端接受的码集与版本 2 相同。

`gbps` 的来源对两个版本一致。分类只用于选择，不改变 wire format；选码不合适时仍会
经过收益回退，保证压缩结果不会比原始字节更大。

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

压缩码 `4` 原为 `chunked-flate`，编解码实现、收发路径和 `compact-bench` 候选都已
删除，保留空号。两侧的 `corpus-measure` 和 Go 的 `policy-replay` 仍保留历史
`flate4k`/`flate8k` 长度列与离线对比，用于和旧 TSV 对齐；这些列不产生 wire body，
也不参与编解码。

## 收益回退

除 raw 和 solid-byte 外，编码结果必须满足：

```text
raw_len - encoded_len >= max(64, ceil(raw_len * 5 / 100))
```

不满足时回退 raw。Go 的 `Encoder.EncodeWithFallback`、Rust `CompactSession` 的候选
检查（`candidate_body`）以及 bench 的 `encode_code_with_fallback` 执行这条规则，解码器
不检查。输入超过 64 KiB 时，Rust `CompactSession` 与 Go
`Encoder`/`EncodeWithFallback` 返回 `raw_too_large`；Go `Context` 不单独检查
`EncodeAt` 的输入长度：solid 输入直接返回 solid，非 solid 输入在版本 1 返回错误，在
版本 2/3 的静态表路径会把编码错误转成 raw。调用方需先把输入限制在 64 KiB 内
（server 在协议层做这件事）。压缩结果超过 64 KiB 时 Go 包装函数与 bench
`encode_code_with_fallback` 回退 raw。`EncoderUnavailable` 等编码器内部错误本身不从
收益线回退：Rust `CompactSession` 在版本 1/2/3 都把它返回给调用方；Go `Context` 在
版本 1 返回错误，在版本 2/3 的静态表编码中遇到编码错误会转为 raw。

## 阈值从哪来

档位表是基准模型的参数，来自现有实现；版本 1 的长度阈值在 `compact/rust/src/codec.rs` 和
`compact/go/version.go`，版本 2/3 的选码由冻结静态表和向量固定，不随档位阈值调整。
`compact-bench` 的输出提供：

- 每个候选的 wire 字节、编码和解码时间；
- 盈亏平衡带宽 `B*`；
- 当前 `Select`/`select` 档位策略相对 oracle 的时间后悔值和字节后悔值。

调整基准档位阈值时先跑基线，再同步改 Go/Rust 的 `Select`/`select`、测试和语料测量
重放，最后用 `--baseline` 确认没有整体回退。版本 2/3 的冻结表或选码需要变更时，
要新建向量目录并按新版本处理，不原地改已冻结的表。

## 区域试压缩与实验策略

Rust 生产 API 和 `network-core`/server 接入不包含 `RegionPolicy`、`AdaptivePolicy`、
`BandwidthEstimator` 等实验策略。Rust 把它们放在 `bench` feature 的 `bench` 模块，
Go 放在 `compact/go/internal/experiment`，只供基准、回放或测试使用，不与生产选择
路径共享状态。server 按会话协商版本使用版本 1 的长度策略或版本 2/3 的冻结静态表。
