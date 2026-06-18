# imgfmt

这里收录 `imgfmt` 子项目的正式文档入口。

## 索引

- [项目说明](./imgfmt.md)
- [VDI](./vdi.md)

## 边界

- `imgfmt` 是纯 `C` 的共享镜像格式 `file` 层
- 它不自带 `io` 实现
- 它不提供 `exe`
- 它只产出库
- 通用公开 SDK 固定在 `include/img`
- 格式专项公开扩展固定在 `include/imgfmt`
