# yumedisk-mkfs

纯 C 的磁盘镜像格式化工具子项目，同时构建第一方格式插件。

## 产物

Windows：

- `yumedisk-mkfs.exe`
- `yumedisk-img.raw.dll`
- `yumedisk-img.vdi.dll`
- `yumedisk-img.vmdk.dll`

Linux：

- `yumedisk-mkfs`
- `yumedisk-img.raw.so`
- `yumedisk-img.vdi.so`
- `yumedisk-img.vmdk.so`

`yumedisk-mkfs` 不链接任何格式插件；可执行文件和插件输出到同一个安装目录，运行时由加载器按可执行文件同目录查找。

## 当前目标

- 输入普通文件路径，镜像格式由 `yumedisk-img.<format>.dll/.so` 提供
- `--format <name>` 显式加载指定插件；未传 `--format` 或传 `--format auto` 时扫描同目录全部插件，按插件声明的扩展名匹配目标路径；目标路径无后缀时按 `raw` 插件匹配
- `AUTO` 不读取文件内容探测格式，也不回退到内置格式
- 第一方 `vmdk` 插件默认创建 `monolithicSparse`，打开时自动识别 `monolithicSparse`、`monolithicFlat`、`twoGbMaxExtentSparse`、`twoGbMaxExtentFlat` 基础盘和父子差分盘（hint/CID 与 VirtualBox DDB UUID 两条父链、只读父盘与写时复制）；支持完整元数据校验与单副本 `SAFE_REPAIR`、内部选项 opt-in 的 `zeroed_grain`（默认创建仍为 version 1/flags 0x3 以兼容 VirtualBox 7.2），以及内部 discard/compact（仅 sparse/`monolithicSparse`）和 `monolithicSparse`/`monolithicFlat` 基础盘 `resize`（差分盘与 split 类型尺寸变化返回 `UNSUPPORTED`）；多 extent、父链规则、修复边界、discard/compact/resize 支持矩阵与能力限制见 [VMDK 插件](../../docs/projects/mkfs/vmdk.md)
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
build/mkfs/yumedisk-mkfs --fs fat16 --path disk.img --new 16 --format raw
build/mkfs/yumedisk-mkfs --fs fat16 --path disk.vdi --new 16 --format vdi
build/mkfs/yumedisk-mkfs --fs fat16 --path disk.vmdk --new 16 --format vmdk
build/mkfs/yumedisk-mkfs -f fat16 --path disk.img --partition mbr
build/mkfs/yumedisk-mkfs --list
```

第三方插件只需包含 `mkfs/include/img/` 的公开头，编译为 `yumedisk-img.<format>.dll/.so` 后放到 `yumedisk-mkfs` 同目录即可加载，不需要修改 `mkfs`。插件 ABI 和加载规则见 [公开 SDK 与插件 ABI](../docs/public/img-sdk.md)。
