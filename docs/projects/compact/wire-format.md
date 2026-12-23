# 数据面压缩 wire format

## 适用范围

`WRITE_AT` 请求的 body 是固定头（offset、length）后接 `u8 compress` 和
`u8[] payload`；`READ_AT` 响应的 body 直接是 `u8 compress` 后接 `u8[] payload`。

`compress` 的取值决定 `payload` 的布局。解压后的长度由协议头里的 `length` 给出，
解码器按这个长度校验结果。

本文件只定义 `compress` 字节和 `payload`。固定头、帧边界、会话和请求配对不在本文范围。

## 压缩码

| code | 名称 | 允许的 compact 版本 | payload |
| ---: | --- | --- | --- |
| 0 | raw | 版本 0/1/2/3 | 原始字节 |
| 1 | zstd-1 | 版本 1/2/3 | 一个完整 zstd 帧，level 1 |
| 2 | zstd-3 | 版本 1/2/3 | 一个完整 zstd 帧，level 3 |
| 3 | zstd-high | 版本 2/3 | 一个完整 zstd 帧，level 10 |
| 4 | reserved | 无实现，所有版本拒绝 | – |
| 5 | delta-u32+zstd-1 | 版本 2/3 | u32 差分后一个完整 zstd 帧，level 1 |
| 6 | shuffle16+zstd-1 | 版本 2/3 | 16 位字节平面重排后一个完整 zstd 帧，level 1 |
| 255 | solid-byte | 所有版本 | 一个字节 |

版本 1 的编码器和解码器只使用 `0/1/2/255`；版本 2/3 另加 `3/5/6`。版本 0 由端点
原生处理 raw/solid，`0/255` 在所有版本一致。保留码 `4` 被所有版本拒绝。

## 通用约束

- `raw_len` 必须满足 `1 <= raw_len <= 65536`。
- `payload` 长度不得超过 `65536`。
- 解码结果必须恰好等于协议头声明的 `length`，否则整帧无效。
- 压缩后的 body 不得大于 `65536`。Go `Encoder.Encode` 按指定码编码时遇到超限结果
  返回 `body_too_large`，`EncodeWithFallback` 回退到 raw；Rust 的 bench 入口
  `encode_code` 对超限候选返回 `body_too_large`，`compressed_len` 只报告长度。
- 除 raw 和 solid-byte 外，压缩后至少要省下 `max(64 B, raw_len 的 5%)`，
  否则回退到 raw。该规则由 Go `EncodeWithFallback`、Rust `CompactSession` 的候选
  检查和 bench 的 `encode_code_with_fallback` 执行，解码器不检查。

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
- 解码器以 `length` 作为输出上限，禁止按帧内声明的更大长度展开；帧头声明的
  content size 和 window 也不得超过 64 KiB。
- 三个码的区别只有压缩级别，解码路径相同。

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

变换后长度与原始长度相同，所以 body 的校验和长度约束与普通 zstd 码一致。输入或
解码后的长度不满足对齐要求时，Rust 返回 `invalid_transform`，Go 的变换函数返回
普通 error。

## code 4（保留未使用）

`4` 原为 `chunked-flate`。该实现已从 Go/Rust codec 和 `compact-bench` 候选删除，当前
没有任何收发路径会生成 `4`；解码器遇到 `4` 按 `unknown_codec` 拒绝。保留该码值只
为避免复用，后续若要重新启用，必须先让两侧具备解码能力再开始发送。

## 兼容与上线顺序

- 版本 0 接受 `0/255`，版本 1 接受 `0/1/2/255`，版本 2/3 接受 `0/1/2/3/5/6/255`。
- 新增压缩码时，先让两侧实现并测试对应版本的解码，再让任意一侧开始发送；只属于
  新版本的码放在新的 compact 版本里。`4` 不在上线集合内，保留未使用。
- `compress` 是逐载荷字段，不需要修改协议版本号；某版本不接受的码仍按无效 body
  返回 `unknown_codec`。

## 解码限制

- 所有解码路径都以协议头的 `length` 作为输出上限。
- zstd 拒绝流结束后的多余字节，也拒绝 window 或 content size 超过 64 KiB 的帧。
- 畸形输入返回错误；Rust 端每个失败都带固定的 `ErrorKind`，Go 端码、长度、解压等
  失败带 `ErrorKind`（变换对齐失败返回普通 error）。测试向量见
  `compact/vectors/v1/malformed.json` 和 `compact/vectors/v2/malformed.json`。
