# imgfmt 资源树与检查器草案归档

归档日期：2026-11-20（草案日期：2026-06-19）

作废日期：2026-12-25

状态：已作废。`mkfs` 改为自包含项目，格式由 `yumedisk-img.<format>.dll/.so` 提供，
插件直接操作 OS 文件句柄并向 `mkfs` 提供逻辑磁盘 `img_io`。原 `imgfmt` 子项目、
`img_file` / `img_file_open` 和资源树 / `img_res_checker` 模型不再沿用。本目录两份
草案只保留原文用于追溯，不再作为执行依据。

完成记录：

- `mkfs` 自包含格式插件重构已完成（2026-12-25），构建、测试和实现取舍见
  [`docs/progress/2026-12-25.md`](../../../progress/2026-12-25.md)。

原归档状态（作废前）：

- 分层草案中的左右接口与统一打开入口已实现，当前实现以 `docs/projects/imgfmt/` 为准。
- 资源树 / `img_res_checker` 模型仍是草案，没有成为当前实现契约；公开面仍是单
  `img_io` 快捷入口。

原归档记录的替代文档（已随 `imgfmt` 删除而失效）：

- `docs/projects/imgfmt/README.md`
- `docs/projects/imgfmt/imgfmt.md`
- `docs/projects/imgfmt/vdi.md`
- [`docs/progress/2026-06-18.md`](../../../progress/2026-06-18.md)
- [`docs/progress/2026-06-19.md`](../../../progress/2026-06-19.md)
