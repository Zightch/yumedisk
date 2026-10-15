# yumedisk-mkfs

纯 C 的磁盘镜像格式化工具子项目。

当前目标：

- 输入普通文件路径，按容器后端处理
- `--format` 显式指定镜像格式，默认 `auto`
- `auto` 打开现有文件时由 `imgfmt` 自己探测
- `auto + --new` 创建新文件时，`.vdi` 后缀创建 `VDI`，其他路径创建 `raw`
- 先按 `GPT` / `MBR` 规划分区窗口
- 在非分区表区域执行快速格式化
- 再回写分区表项
- 默认参数：
  - `sector-size = 512`
  - `align = 8` 扇区
  - `partition = gpt`

当前实现状态：

- 已经实现：
  - CLI 参数解析
  - `img_io` 宿主文件随机 I/O 与空文件创建管理
  - `imgfmt` 静态库链接
  - `img_file` 统一文件级对象
  - `img_file_open` 统一文件级打开入口
  - `raw` / `VDI` 由 `imgfmt` 自己分发和加载
  - `partition/` GPT / MBR 分区表与分区视图
  - `fs/` FAT16 / FAT32 / exFAT 快速格式化
  - `fs/` NTFS 最小可挂载实现

目录：

```text
mkfs/
  cmd/        命令行解析与业务编排
  fs/         FAT16/FAT32/exFAT/NTFS 卷内格式化逻辑
  partition/  GPT/MBR 分区布局、分区表、分区视图
  backend/
    io        宿主文件 I/O 实现
    file      统一文件级对象头
```

构建：

```bash
cmake -S mkfs -B build/mkfs
cmake --build build/mkfs
```

示例：

```bash
build/mkfs/yumedisk-mkfs --fs fat32 --path disk.img --new 64
build/mkfs/yumedisk-mkfs --fs fat16 --path disk.vdi --new 64
build/mkfs/yumedisk-mkfs --fs fat16 --path disk.img --new 64 --format raw
build/mkfs/yumedisk-mkfs --fs fat16 --path disk.vdi --new 64 --format vdi
build/mkfs/yumedisk-mkfs -f fat16 -p disk.img -P mbr
```
