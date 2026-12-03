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
| 4 | 保留未使用 | 无实现 | – |
| 5 | delta-u32+zstd-1 | 版本 2/3 | u32 差分后一个完整 zstd 帧，level 1 |
| 6 | shuffle16+zstd-1 | 版本 2/3 | 16 位字节平面重排后一个完整 zstd 帧，level 1 |
| 255 | solid-byte | 现有 | 一个字节 |

`3` 只有在 compact 版本 2/3 下才能发送；`4` 是保留码，当前 Go/Rust 两侧都没有
编码或解码实现，任何版本的 Context 都拒绝它；`5`/`6` 只属于版本 2/3，版本 1 的
Context 会拒绝；`0`/`255` 在所有版本一致。

## 通用约束

- `raw_len` 必须满足 `1 <= raw_len <= 65536`。
- `payload` 长度不得超过 `65536`。
- 解码结果必须恰好等于协议头声明的 `length`，否则整帧无效。
- 压缩后的 body 不得大于 `65536`；超过时编码器必须回退到 raw。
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

## code 4（保留未使用）

`4` 原为 `chunked-flate`。该实现已从 Go/Rust codec 和基准座子删除，当前没有任何
收发路径会生成 `4`；解码器遇到 `4` 按无效 body 拒绝。保留该码值只为避免复用，
后续若要重新启用必须走“先具备双侧解码能力、再发送”的上线顺序。

## 兼容与上线顺序

- 现有客户端和服务端已经能解码 0、1、2、255。
- 新解码能力必须先于新编码能力上线：先让两侧都能解 `3`，再让任意一侧开始发送。
  `4` 不在上线集合内，保留未使用。
- `compress` 是逐载荷字段，不需要修改协议版本号；未知码仍按现有规则返回无效 body。

## 安全边界

- 所有解码路径都以协议头的 `length` 作为输出上限。
- zstd 拒绝流结束后的多余字节。
- 畸形输入返回稳定类别，测试向量见 `vectors/v1/malformed.json`。
