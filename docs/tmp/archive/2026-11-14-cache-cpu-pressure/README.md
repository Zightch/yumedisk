# cache 瞬时 CPU 压力 TODO 归档

归档日期：2026-11-20（原文日期：2026-11-14）

本目录保存原 `docs/tmp/todo-cache-cpu.md` 的完整原文。该优化已暂停，原文只用于追溯，
不再作为执行依据。

状态：

- 暂停（2026-11-14）：A1（temp IO 并发）、B1（编码许可）、C2（前台 worker 数）都没有
  稳定压低峰值，本轮代码无改动，`temp_io_parallelism` 保持 64。
- 恢复时从“每请求固定成本微基准”或调整验收口径开始，不再调并发旋钮。

替代文档：

- [`docs/projects/cache/perf.md`](../../../projects/cache/perf.md)
- [`docs/projects/cache/runtime-constraints.md`](../../../projects/cache/runtime-constraints.md)
- [`docs/progress/2026-11-13.md`](../../../progress/2026-11-13.md)
- [`docs/progress/2026-11-14.md`](../../../progress/2026-11-14.md)
- [`docs/progress/2026-11-15.md`](../../../progress/2026-11-15.md)

当前活跃 TODO 见 [`docs/tmp/todo-audit-round2.md`](../../todo-audit-round2.md)。
