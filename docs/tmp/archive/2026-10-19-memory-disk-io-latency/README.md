# 内存盘链路 I/O 延迟 TODO 归档

归档日期：2026-11-20（原文最后更新日期：2026-10-19）

本目录保存原 `docs/tmp/todo-memory-disk-io-latency.md` 的完整原文。该 TODO 的读写路径优化
已按日期落到进度归档和当前文档主线，原文只用于追溯，不再作为执行依据。原文中的相对链接
按归档前 `docs/tmp/` 位置书写，归档后不再解析；替代文档以下文为准。

完成情况：

- 4K/1M 直通数据面、批量读写、写 ack 合并进 `WRITE_BATCH`、读批几何、稠密盘超过 4 GiB
  的分块 MDL 集合，均已执行并记录在 2026-10-15 至 2026-10-20 的进度归档。
- 当前读写路径的契约和结构以主线和下文列出的项目文档为准。

替代文档：

- [`docs/progress/2026-10-15.md`](../../../progress/2026-10-15.md)
- [`docs/progress/2026-10-16.md`](../../../progress/2026-10-16.md)
- [`docs/progress/2026-10-17.md`](../../../progress/2026-10-17.md)
- [`docs/progress/2026-10-18.md`](../../../progress/2026-10-18.md)
- [`docs/progress/2026-10-19.md`](../../../progress/2026-10-19.md)
- [`docs/progress/2026-10-20.md`](../../../progress/2026-10-20.md)
- [`docs/protocols/driver-app/concurrency.md`](../../../protocols/driver-app/concurrency.md)
- [`docs/protocols/driver-app/io-lifecycle.md`](../../../protocols/driver-app/io-lifecycle.md)
- [`docs/projects/rust-cli/README.md`](../../../projects/rust-cli/README.md)
- [`docs/development/runtime-structure.md`](../../../development/runtime-structure.md)

当前活跃 TODO 见 [`docs/tmp/todo-audit-round2.md`](../../todo-audit-round2.md)。
