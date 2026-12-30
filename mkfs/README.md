# yumedisk-mkfs

纯 C 的磁盘镜像格式化工具子项目，同时构建第一方格式插件。

## 产物

Windows：

- `yumedisk-mkfs.exe`
- `yumedisk-img.raw.dll`
- `yumedisk-img.vdi.dll`
- `yumedisk-img.vmdk.dll`
- `yumedisk-img.qcow2.dll`

Linux：

- `yumedisk-mkfs`
- `yumedisk-img.raw.so`
- `yumedisk-img.vdi.so`
- `yumedisk-img.vmdk.so`
- `yumedisk-img.qcow2.so`

`yumedisk-mkfs` 不链接任何格式插件；可执行文件和插件输出到同一个安装目录，运行时由加载器按可执行文件同目录查找。

## 当前目标

- 输入普通文件路径，镜像格式由 `yumedisk-img.<format>.dll/.so` 提供
- `--format <name>` 显式加载指定插件；未传 `--format` 或传 `--format auto` 时扫描同目录全部插件，按插件声明的扩展名匹配目标路径；目标路径无后缀时按 `raw` 插件匹配
- `AUTO` 不读取文件内容探测格式，也不回退到内置格式
- 第一方 `qcow2` 插件支持 v3 standalone 基础盘、backing 链（v3 QCOW2/raw 父盘）与外部快照 overlay，以及 `SAFE_REPAIR` 受限泄漏/过度引用 refcount 修复（等价 `qemu-img check -r leaks` 的 over-reference 下调）；默认打开严格校验，不支持 under-count/结构损坏自动修复；与 QEMU 互操作和边界见 [QCOW2 插件](../../docs/projects/mkfs/qcow2.md)
- 第一方 `vmdk` 插件默认创建 `monolithicSparse`，打开时自动识别 `monolithicSparse`、`monolithicFlat`、`twoGbMaxExtentSparse`、`twoGbMaxExtentFlat` 基础盘和父子差分盘（hint/CID 与 VirtualBox DDB UUID 两条父链、只读父盘与写时复制）；支持完整元数据校验与单副本 `SAFE_REPAIR`、内部选项 opt-in 的 `zeroed_grain`（默认创建仍为 version 1/flags 0x3 以兼容 VirtualBox 7.2），以及内部 discard/compact（仅 sparse/`monolithicSparse`）和 `monolithicSparse`/`monolithicFlat` 基础盘 `resize`（差分盘与 split 类型尺寸变化返回 `UNSUPPORTED`）；多 extent、父链规则、修复边界、discard/compact/resize 支持矩阵与能力限制见 [VMDK 插件](../../docs/projects/mkfs/vmdk.md)
- 第一方 `qcow2` 插件支持 v3（compat=1.1）：默认 64 KiB cluster（内部选项支持 512 B–2 MiB 的 2 的幂）、16-bit refcount、112 字节 header 与显式 END 扩展；支持空盘创建、严格元数据校验（含 zero descriptor）、未分配读零、写入分配、部分写、跨 cluster 写、整/部分零写与 zero cluster、共享 cluster/L2 表 COW、内部 `discard_range`、`fill_range`、`flush`、只读、重开和 standalone 基础盘 `resize` grow/shrink；阶段 3 支持 backing 链与外部快照 overlay（父盘支持 v3 QCOW2 多级链与 raw，父盘只读，未分配读取回退与部分写 COW，链深度上限 16 并检测环/重复文件，严格受限相对路径策略拒绝绝对/盘符/UNC/protocol/`..`/控制字符/符号链接逃逸；内部 options 可创建带 `BackingFormat` 扩展的 overlay，公开入口默认仍创建 standalone）；backing 镜像 `resize` 返回 `UNSUPPORTED`；v2/v1、backing 缺/未知格式、快照、bitmap、压缩、加密、extL2、external data、lazy/dirty/corrupt 等明确拒绝；详细边界见 [QCOW2 插件](../../docs/projects/mkfs/qcow2.md)
- 先按 `GPT` / `MBR` 规划分区窗口
- 在非分区表区域执行快速格式化
- 再回写分区表项
- 默认参数：
  - `sector-size = 512`
  - `align = 8` 扇区
  - `partition = gpt`
  - `format = auto`

## 目录

```text
mkfs/
  include/img/        公开 SDK：img_io、状态码、插件 ABI
  src/
    cmd/              命令行解析与流程编排
    loader/           格式名检查、动态加载、ABI 与扩展名校验
    partition/        GPT/MBR 分区布局、分区表、分区视图
    fs/               FAT16/FAT32/exFAT/NTFS 卷内格式化
  formats/
    raw/              yumedisk-img.raw.dll/.so
    vdi/              yumedisk-img.vdi.dll/.so
    vmdk/             yumedisk-img.vmdk.dll/.so
    qcow2/            yumedisk-img.qcow2.dll/.so
    common/           第一方插件私有的标准库缺口封装（文件操作、文本编码严格解码）
  tests/              插件、加载器、SDK 与回归测试
```

## 构建与测试

```bash
cmake -S mkfs -B build/mkfs
cmake --build build/mkfs
(cd build/mkfs && ctest --output-on-failure)
```

只构建产品和插件：

```bash
cmake -S mkfs -B build/mkfs -DMKFS_BUILD_TESTS=OFF
cmake --build build/mkfs
```

## 示例

```bash
build/mkfs/yumedisk-mkfs --fs fat32 --path disk.img --new 64
build/mkfs/yumedisk-mkfs --fs fat16 --path disk.vdi --new 16
build/mkfs/yumedisk-mkfs --fs fat16 --path disk.vmdk --new 16
build/mkfs/yumedisk-mkfs --fs fat16 --path disk.qcow2 --new 16
build/mkfs/yumedisk-mkfs --fs fat16 --path disk.img --new 16 --format raw
build/mkfs/yumedisk-mkfs --fs fat16 --path disk.vdi --new 16 --format vdi
build/mkfs/yumedisk-mkfs --fs fat16 --path disk.vmdk --new 16 --format vmdk
build/mkfs/yumedisk-mkfs --fs fat16 --path disk.qcow2 --new 16 --format qcow2
build/mkfs/yumedisk-mkfs -f fat16 --path disk.img --partition mbr
build/mkfs/yumedisk-mkfs --list
```

第三方插件只需包含 `mkfs/include/img/` 的公开头，编译为 `yumedisk-img.<format>.dll/.so` 后放到 `yumedisk-mkfs` 同目录即可加载，不需要修改 `mkfs`。插件 ABI 和加载规则见 [公开 SDK 与插件 ABI](../docs/public/img-sdk.md)。
