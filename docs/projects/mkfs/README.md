# mkfs

`yumedisk-mkfs` 是独立的纯 `C` 离线镜像格式化工具。

## 索引

- [mkfs 正式文档](./mkfs.md)

## 固定边界

- 一次性命令行工具，不是常驻进程
- `cmd` 负责编排
- `partition` 负责 GPT/MBR 和分区视图
- `fs` 负责具体文件系统格式化
- `backend` 负责跨平台 I/O 差异
