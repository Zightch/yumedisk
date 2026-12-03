# mkfs 镜像格式化工具

`yumedisk-mkfs` 是 `mkfs/` 子项目提供的纯 `C` 命令行工具，用于把普通文件离线格式化成带分区表的磁盘镜像。

它和 `YumeDiskKMDF`、`YumeDiskSCSI`、`AppKernel` 这条运行期宿主链路分离，只负责镜像预处理，不负责会话、挂载、watchdog 或常驻介质面。

## 1. 定位

- 独立的一次性命令行工具，不是常驻进程。
- 目标输入是普通文件路径，按 `imgfmt` 容器后端处理。
- 目标输出是带 `GPT` 或 `MBR` 分区表的文件系统镜像。
- 要求跨平台；文件系统层不直接使用操作系统 API。
- 当前宿主后端固定为程序自带 `img_io`，镜像格式层统一交给 `imgfmt` 的 `img_file_open(...)`。

因此，承载 `SCSI/KMDF` 介质面的“宿主必须常驻”约束不适用于 `yumedisk-mkfs`。

## 2. 功能范围

当前支持的文件系统：

- `FAT16`
- `FAT32`
- `exFAT`
- `NTFS`

当前支持的分区表：

- `gpt`
- `mbr`

不支持：

- `none` 或“整盘无分区表直接格式化”模式
- 直接格式化物理磁盘或依赖平台专用磁盘管理 API

## 3. 参数说明

必选参数：

- `--fs` / `-f`：目标文件系统，取值为 `fat16|fat32|exfat|ntfs`
- `--path` / `-p`：目标文件路径

可选参数：

- `--sector-size` / `-s`：扇区大小，默认 `512`
- `--align` / `-a`：按扇区数表示的对齐参数，默认 `8`
- `--partition` / `-P`：分区表类型，默认 `gpt`
- `--new` / `-n`：创建新文件，参数值为文件大小，单位 `MiB`
- `--yes` / `-y`：修改现有文件时跳过交互确认

当前对齐约定固定为“按扇区数解释”。默认 `8` 扇区，在 `512` 字节扇区下等于 `4096` 字节。

## 4. 执行与确认规则

格式化流程固定为：

1. 解析并校验命令行参数。
2. 打开或创建宿主文件 `io`。
3. 先规划 `GPT` / `MBR` 分区布局。
4. 通过统一 `img_file_open(...)` 打开目标镜像格式，当前首批支持 `RAW` 和 `VDI`。
5. 由 `partition` 层向 `fs` 层暴露一个从 `0` 开始的分区视图。
6. 在该分区视图中写入目标文件系统。
7. 回写或更新分区表。

交互确认规则固定为：

- 指定 `--new` 时直接执行，不进入交互确认。
- 未指定 `--new` 且指定了 `--yes` 时直接执行。
- 未指定 `--new` 且未指定 `--yes` 时，在参数与目标文件都验证通过后进入 `y/n` 交互确认。
- `--new` 场景下即使传入 `--yes`，也视为无影响参数。

## 5. 错误处理规则

以下情况直接报错退出：

- 目标文件已存在且指定了 `--new`
- 目标文件不存在且未指定 `--new`
- 目标文件大小没有按 `--sector-size` 对齐
- `NTFS` 的 `--sector-size` 不是 `512` 或 `4096`
- `NTFS` 的 `--new` 换算后的镜像文件小于 `64 MiB`（不计分区表和文件系统占用），或 `--new` 的 MiB 数乘 `1024 * 1024` 溢出

其他打开失败、只读、随机读写失败等常见 I/O 问题，按普通错误路径返回。

## 6. 代码结构

当前 `mkfs/` 子项目固定拆分为：

```text
mkfs/
  cmd/        命令行解析、确认逻辑、分区表与文件系统编排
  fs/         FAT16/FAT32/exFAT 具体格式化逻辑
    ntfs.c          `mkfs_format_ntfs` 入口，转发到 ntfs/format.c
    ntfs/
      format.c      `ntfs_format_volume` 编排 NTFS 格式化
      plan.c        NTFS 布局规划
      boot.c        启动区与备份启动区
      mft.c         `$MFT` / `$MFTMirr`
      record.c      MFT record 与属性
      index.c       根目录索引
      bitmap.c      `$Bitmap` 与 MFT bitmap
      logfile.c     `$LogFile`
      extents.c     extent 数据写入
      tables.c      `$AttrDef` / `$UpCase` / 系统文件表
  partition/  GPT/MBR 分区布局、分区表维护、分区视图
  backend/
    io/
      io.h           宿主文件 I/O 接口 `img_stdio_file_open`
      stdio_file.c   基于 `FILE*` 的 `img_io` 实现
```

层间职责划分固定为：

- `backend/io` 对外暴露 `img_stdio_file_open`，返回 `imgfmt` 的 `img_io`；这一层只处理宿主文件对象、平台 I/O 差异、文件大小与范围内随机访问。
- `partition` 一方面维护自己的 `GPT/MBR` 元数据，另一方面也实现同样的文件级视图接口，把文件系统可操作区间映射成从 `0` 开始的子区间。
- `fs` 只感知 `imgfmt` 的统一 `img_file` 接口，不直接感知宿主平台或分区表细节。
- NTFS 由 `fs/ntfs.c` 的 `mkfs_format_ntfs` 接收统一入口，再交给 `fs/ntfs/format.c` 的 `ntfs_format_volume`；布局、启动区、MFT、索引、位图、日志和 extent 分别由 `ntfs/` 下的子模块实现。
- `cmd` 负责把参数解析、交互确认、host io 打开、统一 `imgfmt` 文件打开、分区布局、文件系统格式化和分区表写回编排成一条流程。

当前统一 I/O 语义为：

- `img_io`
  - `read_at(offset, length)`
  - `write_at(offset, length)`
  - `fill_range(offset, length, value)`
  - `resize(size_bytes)`
  - `flush()`
- `img_file`
  - `read_at(offset, length)`
  - `write_at(offset, length)`
  - `fill_range(offset, length, value)`
  - `flush()`

其中 `fill_range` 表示把指定范围全部写成同一个字节值，不再限定为只做清零。

## 7. 当前格式化策略

`FAT16`、`FAT32`、`exFAT` 当前都按快速格式化处理：

- 只复写必要的引导扇区、FAT、位图、根目录和其他关键元数据区域
- 不做整卷 `0x00` 或 `0xFF` 全量填充

`NTFS` 当前也是快速格式化，但要求比 FAT 系列更严格：

- 目标是最小可挂载、可读写的 `NTFS 3.1`
- 只处理必要元数据区，不做整卷填充
- 会对局部元数据 extent 做清零，再写入启动区、`$MFT`、`$MFTMirr`、`$LogFile`、`$Bitmap`、`$UpCase` 和根目录索引等最小结构

## 8. 当前能力与已知限制

当前已实现：

- 命令行参数解析与交互确认
- `backend/io` 宿主文件能力
- `imgfmt` 统一文件级打开入口
- `imgfmt` `raw` / `VDI` 文件语义接入
- `GPT/MBR` 分区布局、分区表写回和分区视图
- `FAT16` / `FAT32` / `exFAT` 快速格式化
- 最小可挂载 `NTFS 3.1` 快速格式化

当前已知限制：

- 只做快速格式化，不做整卷填充。
- 分区布局与文件系统支持范围以本文前述参数和策略为准。

挂载读写验证结果见 [mkfs 验证记录](../../validation/mkfs-verification.md)。
