# yumedisk-mkfs

纯 C 的磁盘镜像格式化工具子项目。

当前目标：

- 输入普通文件路径，按 raw block device 处理
- 先按 `GPT` / `MBR` 规划分区窗口
- 在非分区表区域执行快速格式化
- 再回写分区表项
- 默认参数：
  - `sector-size = 512`
  - `align = 8` 扇区
  - `partition = gpt`

当前实现状态：

- 已落地：
  - CLI 参数解析
  - `backend/` 大文件随机访问兼容层
  - `fs/` GPT / MBR 分区表写入
  - `fs/` FAT16 / FAT32 / exFAT 快速格式化
- 已预留后端：
  - `fs/` NTFS

目录：

```text
mkfs/
  backend/  统一字节级 IO 接口与 raw file 兼容层
  fs/       分区布局、分区表和具体文件系统格式化逻辑
  cmd/      命令行参数解析与程序入口
```

构建：

```bash
cmake -S mkfs -B build/mkfs
cmake --build build/mkfs
```

示例：

```bash
build/mkfs/yumedisk-mkfs --fs fat32 --path disk.img --new 64
build/mkfs/yumedisk-mkfs -f fat16 -p disk.img -P mbr
```
