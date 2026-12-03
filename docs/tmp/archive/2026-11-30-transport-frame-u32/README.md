# 传输层 4 字节帧 TODO 归档

归档日期：2026-12-03（原文日期：2026-11-30）

本目录保存原 `todo-transport-frame-u32.md` 的完整原文。改造已完成并验证，
原文只用于追溯，不再作为执行依据。

状态：

- 已完成（2026-11-30），实现提交 `1e409b88`
  （`feat: switch transport framing to u32 length and raise raw limit to 64 KiB`）。
- 帧长度头改为 4 字节大端 `u32be payload_size_m1`，单帧 payload 上限 `66,560` 字节；
  业务单次 raw 上限统一为 64 KiB，协议版本升到 `5`。
- 验证结果见 [`docs/progress/2026-11-30.md`](../../../progress/2026-11-30.md)：
  `server go test ./...` 全绿、`network-core` 144 通过、`compact/go`/`compact/rust`
  通过、`rust-cli` 59 通过、`host-media` 28 通过。

当前口径：

- [`docs/protocols/network/transport.md`](../../../protocols/network/transport.md)
- [`docs/protocols/network/data-plane.md`](../../../protocols/network/data-plane.md)
- [`docs/development/runtime-structure.md`](../../../development/runtime-structure.md)
