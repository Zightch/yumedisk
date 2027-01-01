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
- 公开插件 ABI 为 2：`open` 接收必填 `img_open_result*`，返回 `image_state`（`UNKNOWN` / `CLEAN` / `REPAIRABLE` / `UNREPAIRABLE`）；`img_instance` 为 88 字节并嵌入标准 ByteIO（`io.size_bytes` 是唯一公开容量），字节访问直接调用 `byteio_*`；不带 `SAFE_REPAIR` 的打开不写盘，只读 `SAFE_REPAIR` 遇到可修复项返回 `UNSUPPORTED + REPAIRABLE`，`MUST_CREATE | SAFE_REPAIR` 统一返回 `UNSUPPORTED + UNKNOWN`；旧 ABI 插件（包括 ABI 1 和早期同号开发二进制）由加载器直接报版本不匹配或结构不完整，必须用当前头重建
- 第一方 `raw` 插件没有修复项，正常打开或创建成功返回 `CLEAN`
- 第一方 `vdi` 插件支持 `NORMAL` / `FIXED` / `DIFF` 父子盘；UUID、固定盘块表、基础盘 linkage 以及 journal/未提交尾部恢复统一为检查/修复单一路径，只写盘于可写 `SAFE_REPAIR`；`blocks_allocated` 不一致归 `LAYOUT_ERROR + UNREPAIRABLE`；详细边界见 [VDI 插件](../docs/projects/mkfs/vdi.md)
- 第一方 `vmdk` 插件默认创建 `monolithicSparse`，打开时自动识别 `monolithicSparse`、`monolithicFlat`、`twoGbMaxExtentSparse`、`twoGbMaxExtentFlat` 基础盘和父子差分盘（hint/CID 与 VirtualBox DDB UUID 两条父链、只读父盘与写时复制）；普通打开始终执行 CHECK 检测并上报 `REPAIRABLE` / `UNREPAIRABLE`，可写 `SAFE_REPAIR` 执行单副本 GD/GT 修复（split sparse 先预检全部 extent，父链只读不修复），内部选项 opt-in 的 `zeroed_grain`（默认创建仍为 version 1/flags 0x3 以兼容 VirtualBox 7.2），以及内部 discard/compact（仅 sparse/`monolithicSparse`）和 `monolithicSparse`/`monolithicFlat` 基础盘 `resize`（差分盘与 split 类型尺寸变化返回 `UNSUPPORTED`）；多 extent、父链规则、修复边界、discard/compact/resize 支持矩阵与能力限制见 [VMDK 插件](../docs/projects/mkfs/vmdk.md)
- 第一方 `qcow2` 插件支持 v3（compat=1.1）：默认 64 KiB cluster（内部选项支持 512 B–2 MiB 的 2 的幂）、16-bit refcount、112 字节 header 与显式 END 扩展；支持空盘创建、严格元数据校验（含 zero descriptor）、未分配读零、写入分配、部分写、跨 cluster 写、整/部分零写与 zero cluster、共享 cluster/L2 表 COW、内部 `discard_range`、`fill_range`、`flush`、只读、重开和 standalone 基础盘 `resize` grow/shrink；泄漏/过度引用不带 `SAFE_REPAIR` 返回 `LAYOUT_ERROR + REPAIRABLE`，`READ_ONLY | SAFE_REPAIR` 返回 `UNSUPPORTED + REPAIRABLE`，可写 `SAFE_REPAIR` 按 `qemu-img check -r leaks` 等价的 over-reference 下调修复并返回 `OK + CLEAN`；under-count、结构损坏和父盘泄漏归 `LAYOUT_ERROR + UNREPAIRABLE`；阶段 3 支持 backing 链与外部快照 overlay（父盘支持 v3 QCOW2 多级链与 raw，父盘只读，未分配读取回退与部分写 COW，链深度上限 16 并检测环/重复文件，严格受限相对路径策略拒绝绝对/盘符/UNC/protocol/`..`/控制字符/符号链接逃逸；内部 options 可创建带 `BackingFormat` 扩展的 overlay，公开入口默认仍创建 standalone）；backing 镜像 `resize` 返回 `UNSUPPORTED`；v2/v1、backing 缺/未知格式、快照、bitmap、压缩、加密、extL2、external data、lazy/dirty/corrupt 等明确拒绝；详细边界见 [QCOW2 插件](../docs/projects/mkfs/qcow2.md)
- 先按 `GPT` / `MBR` 规划分区窗口
- 在非分区表区域执行快速格式化
- 再回写分区表项
- 参数：
  - `--file-system` / `-fs`：`fat16` / `fat32` / `ntfs` / `exfat`
  - `--format` / `-fmt`：默认 `auto`
  - `--sector-size` / `-s`：默认 `512`
  - `--align` / `-a`：默认 `8` 扇区
  - `--partition`：默认 `gpt`
  - `--repair` / `-r`：跳过修复询问，允许直接修复可安全修复的已有镜像
  - `--yes` / `-y`：只跳过数据覆盖确认，不授权修复
- 已有镜像不带 `--repair` 时先以不带 `SAFE_REPAIR` 的可写 `open` 打开且不写盘：`CLEAN` 进入覆盖确认，`LAYOUT_ERROR + REPAIRABLE` 询问是否先修复，其他错误直接退出；`--new` 忽略 `--repair` 和 `--yes`。旧参数 `--fs`、`-f`、`-F` 已移除
- 直接 C 接口：`mkfs/include/mkfs/` 提供 `status.h`、`partition.h`、`filesystem.h`、`format.h`；调用方提供可写整盘 `byteio` 与参数即可使用 `mkfs_format_disk` 完成单分区格式化，或分别调用分区规划/打开/写表与文件系统格式化组件。`mkfs_partition_plan_prepare` 生成不可变规划句柄，内部 `mkfs_format_disk_with_plan`、`mkfs_partition_open_planned` 与 `mkfs_partition_write_table_planned` 复用同一份计划并校验实际整盘容量；对外的可变 `mkfs_partition_layout` 入口仍完整严格校验范围、一致性与防篡改。CLI 的 `--new` 在打开/创建插件前完成布局与容量预检，失败时不产生目标文件。组件不依赖路径、插件加载器、CLI、Media 或 `img_status`，示例见 `examples/minimal-format/`

## 目录

```text
mkfs/
  include/img/        公开 SDK：img_instance（ABI 2，嵌入 ByteIO）、状态码、插件 ABI
  include/mkfs/       公开格式化 C 接口：status、partition、filesystem、format
  src/
    common/           共享 mkfs_status 与字节/对齐工具（mkfs-common）
    cmd/              命令行解析、交互确认、插件打开与退出码编排
    loader/           格式名检查、动态加载、ABI、扩展名校验与模块保活
    partition/        GPT/MBR 规划、有界分区 ByteIO 与分区表写入（mkfs-partition）
    fs/               FAT16/FAT32/exFAT/NTFS 卷内格式化（mkfs-fs）
    format/           整盘格式化编排（mkfs-format）
  formats/
    raw/              yumedisk-img.raw.dll/.so
    vdi/              yumedisk-img.vdi.dll/.so
    vmdk/             yumedisk-img.vmdk.dll/.so
    qcow2/            yumedisk-img.qcow2.dll/.so
    common/           第一方插件私有的标准库缺口封装（文件操作、文本编码严格解码）
  examples/minimal-format/  调用方内存整盘的最小 C 格式化示例
  tests/              组件、客户端、插件、加载器、跨语言与回归测试
```

`mkfs-format` 只链接 `mkfs-partition`、`mkfs-fs` 与 `mkfs-common`；`mkfs-partition` 和 `mkfs-fs` 互不依赖，也不依赖 `mkfs-loader` 或 `img/` 公开插件头。`mkfs-format` 的顺序固定为规划、校验、格式化为分区、释放分区上下文、写表、整盘同步，失败通过 `mkfs_format_outcome.failed_step` 记录步骤。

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

CTest 同时运行原有镜像/SDK/CLI 回归与新增的 `mkfs-partition-tests`、`mkfs-fs-tests`、`mkfs-format-tests`、`mkfs-minimal-format-example`。跨语言公共 ABI 实测脚本：

```bash
bash mkfs/tests/run_cross_language_format.sh build/mkfs-mingw
```

最小示例可从干净目录只链接静态格式化组件编译运行，详见 [示例说明](./examples/minimal-format/README.md)。布局迁移对照可运行 `python mkfs/tests/compare_layouts.py --fs <fat16|fat32|exfat|ntfs> --table <gpt|mbr> <baseline.img> <new.img>`。

## 示例

```bash
build/mkfs/yumedisk-mkfs --file-system fat32 --path disk.img --new 64
build/mkfs/yumedisk-mkfs --file-system fat16 --path disk.vdi --new 16
build/mkfs/yumedisk-mkfs --file-system fat16 --path disk.vmdk --new 16
build/mkfs/yumedisk-mkfs --file-system fat16 --path disk.qcow2 --new 16
build/mkfs/yumedisk-mkfs --file-system fat16 --path disk.img --new 16 --format raw
build/mkfs/yumedisk-mkfs --file-system fat16 --path disk.vdi --new 16 --format vdi
build/mkfs/yumedisk-mkfs --file-system fat16 --path disk.vmdk --new 16 --format vmdk
build/mkfs/yumedisk-mkfs --file-system fat16 --path disk.qcow2 --new 16 --format qcow2
build/mkfs/yumedisk-mkfs -fs fat16 --path disk.img --partition mbr
build/mkfs/yumedisk-mkfs --file-system fat16 -fmt raw --path disk.img --new 16
build/mkfs/yumedisk-mkfs --file-system fat16 --path disk.vdi --repair --yes
build/mkfs/yumedisk-mkfs --list
```

第三方插件只需包含 `mkfs/include/img/` 的公开头，按 ABI 2 实现 `open`（填写 `img_instance` 管理回调、嵌入 `byteio` 与 `img_open_result.image_state`；字节访问直接调用 `byteio_*` 并传入 `&instance.io`），编译为 `yumedisk-img.<format>.dll/.so` 后放到 `yumedisk-mkfs` 同目录即可加载，不需要修改 `mkfs`。插件 ABI 和加载规则见 [公开 SDK 与插件 ABI](../docs/public/img-sdk.md)。
