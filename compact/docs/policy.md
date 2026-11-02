# 选择策略

策略只回答“先试哪个压缩码”。编码后没有达到最小收益时，由
`encode_with_fallback` / `EncodeWithFallback` 回退到 raw，策略不再参与。

## 输入

```text
payload 字节 + 长度 + 档位
```

策略不读取链路参数，也不维护历史状态。同样的输入和档位必须得到同样的压缩码。

## 档位

| 档位 | 用途 | 取向 |
| --- | --- | --- |
| `cpu` | 本机、高带宽、CPU 紧张 | 少压缩，优先 zstd-1 |
| `balanced` | 默认 | 中长载荷用 zstd-3，大载荷用分块 flate |
| `network` | 高延迟、按流量计费、上行受限 | 更早切到分块 flate |

档位是配置项，不是运行时自动探测结果。自动选择需要可靠的链路测量，当前不做。

## 载荷分类

分类只读取最多 4096 个等距采样字节，成本固定，不随载荷长度增长：

1. 空输入 → `empty`。
2. 全字节相同 → `solid-byte`。
3. 采样中零字节占比 `>= 70%` → `sparse`。
4. 零字节占比 `>= 20%` → `structured`。
5. 不同字节数 `<= 64` 且可打印字符占比 `>= 80%` → `text`。
6. 不同字节数 `>= 200` 且零字节占比 `< 5%` → `incompressible`。
7. 可打印字符占比 `>= 80%` → `text`。
8. 其余 → `structured`。

可打印字符包括 `0x21..0x7E`、空格、`\r`、`\n`、`\t`。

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

调整阈值时先跑基线，再改 `policy.rs` 和 `policy.go`，最后用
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

## 为什么不做逐请求探测

逐请求先压缩一遍再比较收益，等于把候选的编码成本付两次。当前实现直接按分类和长度
选择，只有选中候选的编码成本，没有额外探测成本。需要更细的选择时，优先在座子里
验证收益，再决定是否引入采样探测。
