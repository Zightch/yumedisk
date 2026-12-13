# 归档索引

本目录保存未完成、暂停、被替代或仍有保留意见的 `docs/tmp` 文档。已完成的 TODO
直接删除，由 `docs/progress/` 记录完成事实，不进入本目录。归档只用于追溯，不再
作为执行依据；每个子目录的 `README.md` 写明状态和替代文档。

| 归档目录 | 内容 | 状态 |
| --- | --- | --- |
| [`2026-06-18-panel-browser-import/`](./2026-06-18-panel-browser-import/README.md) | `panel` 控制面草案、浏览器导入概念图 | 控制面暂停；浏览器导入已由 `tauri-client` 承接 |
| [`2026-06-19-imgfmt-resource-model/`](./2026-06-19-imgfmt-resource-model/README.md) | `imgfmt` 分层草案、资源树/检查器草案 | 分层已实现；资源检查器仍是草案 |
| [`2026-11-14-cache-cpu-pressure/`](./2026-11-14-cache-cpu-pressure/README.md) | cache 瞬时 CPU 压力 TODO | 暂停，代码无改动 |
| [`2026-11-20-marketing-drafts/`](./2026-11-20-marketing-drafts/README.md) | 宣传草案、视频剧本、逐字稿与分镜图 | 暂停，非技术文档 |
| [`2026-12-03-windows-driver-troubleshooting/`](./2026-12-03-windows-driver-troubleshooting/README.md) | `POST_READ_SLOT` 时代的驱动排查笔记 | 已归档；有效步骤见 [`projects/driver/testing.md`](../../projects/driver/testing.md) |
| [`2026-12-03-close-fail-fast/`](./2026-12-03-close-fail-fast/README.md) | 关闭路径 fail-fast 设计草案与验证 TODO | 实现已落地；剩余验证项保留，契约见 [`close-invariants.md`](../../protocols/driver-app/close-invariants.md) |
| [`2026-12-04-vdi-journal-recovery/`](./2026-12-04-vdi-journal-recovery/README.md) | VDI 日志恢复的四个问题与坏日志处理方向 | 暂缓；本轮不改代码 |
| [`2026-12-07-srb-ownership-vs-platform-timeout/`](./2026-12-07-srb-ownership-vs-platform-timeout/README.md) | C3：SRB 所有权 × 平台超时（三种形态与残余风险） | 暂缓；按 `SRB_IO_CONTROL.Timeout = 3600` 口径继续 |
| [`2026-12-12-backendrust-v2/`](./2026-12-12-backendrust-v2/README.md) | BackendRust v2 公开面、每盘 commit 生命周期与迁移计划 | 暂停；见 [`progress/2026-12-12`](../../progress/2026-12-12.md) |

当前活跃 TODO 见 [`docs/tmp/2026-12-12-driver-ak-followups.md`](../2026-12-12-driver-ak-followups.md)。
`docs/tmp/` 下除本目录外只保留当前轮未完成工作；已完成的 TODO 直接删除，不归档。
