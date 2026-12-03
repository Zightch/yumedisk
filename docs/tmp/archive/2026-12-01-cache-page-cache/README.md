# Cache flush 统一改造 TODO 归档

归档日期：2026-12-03（原文日期：2026-12-01）

本目录保存原 `todo-cache-page-cache.md` 的完整原文。改造已完成并落地，
原文只用于追溯，不再作为执行依据。

状态：

- 已完成（2026-12-01）：`flush` 取代 `pre_write`，成为唯一脏数据层；补齐 TTL、
  字节容量和跨请求合并。
- 主要实现提交：`78d46a39`（`feat(cache): replace temp with range flush and add 4 KiB
  block tuning`）、`4cda32cd`（`cache: unify flush as the only dirty layer and drop
  pre_write`）。
- 验证：`cache cargo test` 90 通过；端到端回归见
  [`docs/validation/cache-flush-unification-regression-2026-12-01.md`](../../../validation/cache-flush-unification-regression-2026-12-01.md)。
- 原文提出的后续读路径改造已单独落地并归档到
  [`../2026-12-01-cache-read-span/`](../2026-12-01-cache-read-span/README.md)。

当前口径：

- [`docs/projects/cache/README.md`](../../../projects/cache/README.md)
- [`docs/projects/cache/flush.md`](../../../projects/cache/flush.md)
- [`docs/projects/cache/runtime-constraints.md`](../../../projects/cache/runtime-constraints.md)
