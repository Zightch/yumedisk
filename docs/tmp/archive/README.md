# 归档索引

本目录保存已结束、已暂停或被替代的 `docs/tmp` 文档。归档只用于追溯，不再作为执行依据。
每个子目录的 `README.md` 写明状态和替代文档。

| 归档目录 | 内容 | 状态 |
| --- | --- | --- |
| [`2026-06-18-panel-browser-import/`](./2026-06-18-panel-browser-import/README.md) | `panel` 控制面草案、浏览器导入概念图 | 控制面暂停；浏览器导入已由 `tauri-client` 承接 |
| [`2026-06-19-imgfmt-resource-model/`](./2026-06-19-imgfmt-resource-model/README.md) | `imgfmt` 分层草案、资源树/检查器草案 | 分层已实现；资源检查器仍是草案 |
| [`2026-11-14-cache-cpu-pressure/`](./2026-11-14-cache-cpu-pressure/README.md) | cache 瞬时 CPU 压力 TODO | 暂停，代码无改动 |
| [`2026-11-20-marketing-drafts/`](./2026-11-20-marketing-drafts/README.md) | 宣传草案、视频剧本、逐字稿与分镜图 | 暂停，非技术文档 |
| [`2026-11-30-transport-frame-u32/`](./2026-11-30-transport-frame-u32/README.md) | 传输层 4 字节帧长度 TODO | 已完成并验证（2026-11-30，`1e409b88`） |
| [`2026-12-01-cache-page-cache/`](./2026-12-01-cache-page-cache/README.md) | cache flush 统一改造 TODO | 已完成（2026-12-01，`78d46a39`/`4cda32cd`） |
| [`2026-12-01-cache-read-span/`](./2026-12-01-cache-read-span/README.md) | cache 读路径整段下发 TODO | 实现已落地；验收 +180 ms 未达 ±50 ms，不再作为执行依据 |
| [`2026-12-03-windows-driver-troubleshooting/`](./2026-12-03-windows-driver-troubleshooting/README.md) | `POST_READ_SLOT` 时代的驱动排查笔记 | 已归档；有效步骤见 [`projects/driver/testing.md`](../../projects/driver/testing.md) |

当前活跃 TODO 见 [`docs/tmp/todo-network-cache-slow-link.md`](../todo-network-cache-slow-link.md)；
`docs/tmp/` 下除本目录外只保留这一份活跃待办。
