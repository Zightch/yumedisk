# mkfs 验证记录

本文记录 `yumedisk-mkfs` 的基础验证结果。功能、参数和格式化策略见 [mkfs 文档](../projects/mkfs/mkfs.md)。

## 1. 已完成验证

- Windows `10/11` 原生挂载读写验证
- WSL 下在 Linux 文件系统内重新编译后，通过 `loop + mount`、`exfat-fuse`、`ntfs-3g` 做基础挂载读写验证
- `mkfs/tests` 自动化测试覆盖 RAW/VDI/VMDK/QCOW2 插件、加载器、C/C++ 插件 ABI、`AUTO` 扩展名匹配、逻辑 `resize`、`flush` 后重开、多文件/父盘边界，以及 FAT16/FAT32/exFAT/NTFS 的 GPT/MBR 格式化回归；Windows 与 Linux 使用同一份插件源码构建运行
- 手动参数矩阵（Windows MSVC、VM Debian GCC）覆盖 `RAW`/`VDI` × `GPT`/`MBR` × `FAT16`/`FAT32`/`exFAT`/`NTFS` 共 16 组有效组合，以及非法参数、缺失/损坏/旧 ABI/错误入口/扩展名冲突插件、`AUTO` 遇到无效候选等故障路径
- VM Debian 使用 `vboximg-mount` 验证 VDI 分区表与文件系统：`vboximg-mount --list` 正确列出 GPT/MBR 分区；挂载后的 `vol0` 通过 `fsck.fat`（FAT16/FAT32）、`fsck.exfat`（exFAT）和 `ntfsfix -n`（NTFS）检查
- 手动测试确认 VDI 仅支持 512 字节逻辑扇区；`--sector-size 4096` 对 VDI 返回 `UNSUPPORTED`，对 RAW 仍可用

## 2. 未完成项

- 手动测试覆盖当前参数、文件系统和故障路径；后续新增文件系统或布局能力时，需要补充对应的挂载与损坏恢复验证。
