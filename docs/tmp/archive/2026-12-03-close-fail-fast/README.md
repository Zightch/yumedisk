# 关闭路径 fail-fast（归档）

本目录保存关闭路径 fail-fast 的设计草案和验证 TODO，只用于追溯，不再作为执行依据。

| 文件 | 内容 | 状态 |
| --- | --- | --- |
| [`2026-12-03-abnormal-close-redesign.md`](./2026-12-03-abnormal-close-redesign.md) | abandon 问题、A-E 方案和引入提交分析 | 历史设计输入；方案 A/C 的结论已被 fail-fast 取代 |
| [`todo-fail-fast后验证.md`](./todo-fail-fast后验证.md) | fail-fast 实现后的剩余验证项 | 实现已落地；release 硬挂确认、长稳压测、cleanup 延迟注入和并发生命周期压测未执行完 |

实现和当前契约：

- 当前关闭契约：[`docs/protocols/driver-app/close-invariants.md`](../../../protocols/driver-app/close-invariants.md)
- 完成事实和验证结果：[`docs/progress/2026-12-03/2026-12-03.md`](../../../progress/2026-12-03/2026-12-03.md)
- 实现提交：`83c9ab0a`、`ab447cdc`；文档提交：`f9610bf0`、`b7e44428`
