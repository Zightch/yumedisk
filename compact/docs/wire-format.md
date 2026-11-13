# 数据面压缩 wire format v1

## 适用范围

`READ_AT` 响应和 `WRITE_AT` 请求的 body 都包含：

```text
offset / length 等固定头
u8   compress
u8[] payload
```

`compress` 的取值决定 `payload` 的布局。解压后的长度由协议头里的 `length` 给出，
解码器必须按这个长度校验结果。

本文件只定义 `compress` 字节和 `payload`。固定头、帧边界、会话和请求配对不在本文范围。

## 压缩码

| code | 名称 | 状态 | payload |
| ---: | --- | --- | --- |
| 0 | raw | 现有 | 原始字节 |
| 1 | zstd-1 | 现有 | 一个完整 zstd 帧，level 1 |
| 2 | zstd-3 | 现有 | 一个完整 zstd 帧，level 3 |
| 3 | zstd-high | 版本 2/3 | 一个完整 zstd 帧，level 10 |
| 4 | chunked-flate | 仅 codec/bench | 分块 raw deflate |
| 5 | delta-u32+zstd-1 | 版本 2/3 | u32 差分后一个完整 zstd 帧，level 1 |
| 6 | shuffle16+zstd-1 | 版本 2/3 | 16 位字节平面重排后一个完整 zstd 帧，level 1 |
| 255 | solid-byte | 现有 | 一个字节 |

`3` 只有在 compact 版本 2/3 下才能发送；`4` 只在 codec、bench 和 wire 级向量里
存在，版本 2/3 的 Context 会拒绝它；`5`/`6` 只属于版本 2/3，版本 1 的 Context
会拒绝；`0`/`255` 在所有版本一致。

## 通用约束

- `raw_len` 必须满足 `1 <= raw_len <= 61440`。
- `payload` 长度不得超过 `61440`。
- 解码结果必须恰好等于协议头声明的 `length`，否则整帧无效。
- 压缩后的 body 不得大于 `61440`；超过时编码器必须回退到 raw。
- 除 raw 和 solid-byte 外，压缩后至少要省下 `max(64 B, raw_len 的 5%)`，
  否则发送方应回退到 raw。该规则由策略层执行，解码器不检查。

## raw

```text
payload = raw bytes
```

`len(payload)` 必须等于 `length`。

## zstd-1 / zstd-3 / zstd-high

```text
payload = 一个完整 zstd 帧
```

- 不允许多个拼接帧。
- 不允许帧结束后还有多余字节。
- 解码器按 `length` 设置输出上限，禁止按帧内声明的更大长度展开。

三个码的区别只有压缩级别。解码路径相同。

## solid-byte

```text
payload = [value]   恰好 1 字节
```

解码时把 `value` 重复 `length` 次。`length` 必须大于 0，payload 必须恰好 1 字节。

## 变换码

`5` 和 `6` 的 payload 都是“变换后的原始字节做 zstd-1”，变换本身不进 wire：

- `5`：把输入按 little-endian `u32` 做一阶差分（第一个字保留，之后 `w[i]-w[i-1]`
  按 32 位回绕），长度必须是 4 的倍数；解码先解 zstd，再做前缀和还原；
- `6`：把输入按 16 位样本拆成低字节平面和高字节平面（低字节全部在前），长度必须
  是 2 的倍数；解码先解 zstd，再按平面交错还原。

变换后长度与原始长度相同，所以 body 的校验和长度约束与普通 zstd 码一致。

## chunked-flate

### 头部

```text
偏移  长度  字段
0     1     format_version = 1
1     2     chunk_size，小端 u16，只允许 4096 或 8192
3     2     chunk_count，小端 u16
5     ...   chunk_count 个分块
```

`chunk_count` 必须等于 `ceil(length / chunk_size)`。解码器不根据字节流自行推断数量。

### 分块

```text
偏移  长度  字段
0     2     payload_len，小端 u16
2     1     flags
3     ...   payload_len 字节的 payload
```

`flags` 当前只使用 bit0：

| flags | 含义 | payload |
| ---: | --- | --- |
| 0 | 该块经过 raw deflate 压缩 | 一个独立的 raw deflate 流 |
| 1 | 该块按原始字节保存 | 该块的原始字节 |

其余位必须为 0。

每个分块的原始长度由块大小和 `length` 计算：除最后一块外都是 `chunk_size`，
最后一块是 `length % chunk_size`，整除时等于 `chunk_size`。

### 分块校验

- `format_version` 不是 1：拒绝。
- `chunk_size` 不是 4096 或 8192：拒绝。
- `chunk_count` 与 `ceil(length / chunk_size)` 不一致：拒绝。
- `flags` 含 bit0 之外的位：拒绝。
- flags 为 1 时，`payload_len` 必须等于该块原始长度。
- flags 为 0 时，`payload_len` 不得超过该块原始长度，解压结果必须恰好等于该块长度。
- 所有分块处理完后必须正好用完 payload，多余字节拒绝。

`payload_len` 让解码器可以跳过不压缩的块，也避免依赖 deflate 实现是否暴露
“本次流消耗了多少输入字节”。

### 示例

`length = 8193`、`chunk_size = 4096`：

```text
chunk_count = 3
chunk 0: 4096 字节
chunk 1: 4096 字节
chunk 2: 1 字节
```

如果第 2 块压缩后反而更大，编码器写 `flags = 1`、`payload_len = 1`、一个原始字节。

## 兼容与上线顺序

- 现有客户端和服务端已经能解码 0、1、2、255。
- 新解码能力必须先于新编码能力上线：先让两侧都能解 3 和 4，再让任意一侧开始发送。
- `compress` 是逐载荷字段，不需要修改协议版本号；未知码仍按现有规则返回无效 body。

## 安全边界

- 所有解码路径都以协议头的 `length` 作为输出上限。
- 分块解码逐块限制输出，累计输出不得超过 `length`。
- zstd 和 deflate 都拒绝流结束后的多余字节。
- 畸形输入返回稳定类别，测试向量见 `vectors/v1/malformed.json`。
