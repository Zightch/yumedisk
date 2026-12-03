# Cache 读路径整段下发 TODO 归档

归档日期：2026-12-03（原文日期：2026-12-01）

本目录保存原 `todo-cache-read-span.md` 的完整原文。实现已落地，但验收
+180 ms 未达 ±50 ms 目标，不再作为执行依据。

状态：

- 实现已落地（2026-12-01，提交 `4d8eaae0`）：`read_locked` 在逐块路径前先尝试
  块对齐的缺失跨度整段读，远端请求数从 16 × 4096 降到 32768 + 24576，与直通一致。
- 验收未达：L3（2 Mbps、无附加延时）压缩关 `auth→volume` 差距只从 +225 ms 收到
  +180 ~ +192 ms，目标是 ±50 ms 内。
- 后续结论：L3 是带宽受限模型，请求数不是瓶颈；给链路加传播延时后 cache 反超
  1.6–2.3 倍，链路模型与后续对比见
  [`docs/validation/cache-read-span-and-link-model-2026-12-01.md`](../../../validation/cache-read-span-and-link-model-2026-12-01.md)。
- 2026-12-02 的匹配对与公网对比见
  [`docs/validation/cache-ab-matched-pairs-2026-12-02.md`](../../../validation/cache-ab-matched-pairs-2026-12-02.md)、
  [`docs/validation/cache-public-vs-preoptimization-2026-12-02.md`](../../../validation/cache-public-vs-preoptimization-2026-12-02.md)。

当前口径：

- [`docs/projects/cache/README.md`](../../../projects/cache/README.md)
- [`docs/projects/cache/usage-model.md`](../../../projects/cache/usage-model.md)
- [`docs/projects/cache/orchestration.md`](../../../projects/cache/orchestration.md)
