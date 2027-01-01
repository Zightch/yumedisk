# mkfs 镜像格式化工具

`yumedisk-mkfs` 是 `mkfs/` 子项目提供的纯 `C` 命令行工具，用于把普通文件离线格式化成带分区表的磁盘镜像。

它和 `YumeDiskKMDF`、`YumeDiskSCSI`、`AppKernel` 这条运行期宿主链路分离，只负责镜像预处理，不负责会话、挂载、watchdog 或常驻介质面。

## 1. 定位

- 独立的一次性命令行工具，不是常驻进程。
- 目标输入是普通文件路径，镜像格式由同目录的 `yumedisk-img.<format>.dll/.so` 插件提供。
- 目标输出是带 `GPT` 或 `MBR` 分区表的文件系统镜像。
- `MBR` 要求分区起始 LBA、扇区数和最后一个 LBA 都能用 32 位无符号整数表示；超出范围时选择 `GPT`。
- 要求跨平台；文件系统层只通过逻辑磁盘的 `byteio` 读写。
- `yumedisk-mkfs` 不链接任何格式插件，也不内置格式名到扩展名的表。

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

当前第一方格式插件：

- `raw`：声明 `.img` 和 `.raw`，逻辑磁盘直接对应单个宿主文件
- `vdi`：声明 `.vdi`，行为见 [VDI 插件](./vdi.md)
- `vmdk`：声明 `.vmdk`，默认创建 `monolithicSparse`，支持独立 descriptor 的 `monolithicFlat`、`twoGbMaxExtentSparse`、`twoGbMaxExtentFlat` 创建与四类自动识别打开，并支持父子差分盘（hint/CID 与 VirtualBox DDB UUID 父链、只读父盘与 COW、内部 API 创建子盘）、内部 discard/compact 与受限 `resize`，行为见 [VMDK 插件](./vmdk.md)
- `qcow2`：声明 `.qcow2`，默认创建 v3 standalone 基础盘，支持严格校验、zero/discard、受限 `resize`、backing 链与外部快照 overlay，行为见 [QCOW2 插件](./qcow2.md)

当前尚未实现：

- `VMDK` 的 `twoGbMaxExtentSparse`/`twoGbMaxExtentFlat` 尺寸变化 resize（同尺寸成功、尺寸变化 `UNSUPPORTED`）与差分盘容量变化 resize（`UNSUPPORTED`）
- `VHD`
- `VHDX`

## 3. 参数说明

必选参数：

- `--file-system` / `-fs`：目标文件系统，取值为 `fat16|fat32|exfat|ntfs`（大小写不敏感）
- `--path`：目标文件路径

可选参数：

- `--format` / `-fmt`：格式选择，`auto` 或插件格式名，默认 `auto`
- `--sector-size` / `-s`：扇区大小，默认 `512`；VDI 插件只支持 `512`，其他值返回 `UNSUPPORTED`
- `--align` / `-a`：按扇区数表示的对齐参数，默认 `8`
- `--partition`：分区表类型，默认 `gpt`
- `--new` / `-n`：创建新文件，参数值为逻辑盘容量，单位 `MiB`
- `--repair` / `-r`：跳过修复询问，允许直接修复可安全修复的已有镜像
- `--yes` / `-y`：修改现有文件时跳过数据覆盖确认，不授权修复
- `--list` / `-ls`：列出可执行文件同目录中当前能找到的格式插件，列完退出
- `--help` / `-h`：打印帮助并退出

参数名区分大小写，长参数必须完整书写，不支持前缀缩写。旧参数 `--fs`、`-f`、`-F`、`-p`、`-P` 已移除，传入时返回 `INVALID_ARGUMENT`。

`--format` 的规则：

- 显式 `--format <name>`：只加载可执行文件同目录的 `yumedisk-img.<name>.dll/.so`，不扫描其他插件；格式名按 `[a-z0-9][a-z0-9_-]*` 校验并转为小写。
- 未传 `--format` 或传 `--format auto`：扫描可执行文件同目录全部 `yumedisk-img.<name>.dll/.so`，加载并校验全部候选，按插件描述声明的扩展名匹配目标路径最后一个小写化扩展名，只对唯一匹配插件调用 `open`。
- `AUTO` 模式目标路径无后缀（最后一个 `.` 后没有字符或没有 `.`）时按 `RAW` 处理，选择名为 `raw` 的插件；目录中没有 `raw` 插件时仍返回 `IMG_STATUS_PLUGIN_NO_MATCH`。`.img`、`.raw` 仍由 `raw` 插件声明的扩展名匹配，显式 `--format` 不受影响。
- `AUTO` 不读取文件内容探测格式，也不回退到任何内置格式；无匹配、冲突或候选插件校验失败时返回对应错误。
- 加载目录固定为可执行文件同目录，不搜索当前工作目录、`PATH` 或 `LD_LIBRARY_PATH`。

当前对齐约定固定为“按扇区数解释”。默认 `8` 扇区，在 `512` 字节扇区下等于 `4096` 字节。

## 4. 执行与确认规则

格式化流程固定为：

1. 解析并校验命令行参数；`--new` 在插件打开/创建文件前按目标容量规划一次 `GPT` / `MBR` 布局并校验文件系统容量限制（NTFS 先布局后容量），预检失败直接返回原状态且不产生目标文件，成功时把同一不可变规划句柄留给本次执行。
2. 用 `--format` 或 `AUTO` 选择插件并打开逻辑盘，打开方式由 `--new`、`--repair` 和镜像状态决定；必要时完成修复与覆盖确认；已有镜像的布局在打开后按实际容量规划一次。
3. 进入 `mkfs_format_disk`（或复用预检句柄的 `mkfs_format_disk_with_plan`）：校验请求几何、实际整盘容量与预检计划一致，再校验目标文件系统的整盘容量限制；不一致返回 `LAYOUT_ERROR` 且不写盘。
4. 分区组件以不可变计划把整盘 ByteIO 映射成从 `0` 开始的有界分区字节视图；映射上下文由分区组件持有。
5. 文件系统组件只消费分区 ByteIO、逻辑扇区大小、起始 LBA 与对齐参数，按分区 ByteIO 长度写入目标文件系统并返回 MBR 类型。
6. 文件系统访问结束后先释放分区上下文，只有格式化成功才调用分区组件写表（GPT 主备表或按格式化器 MBR 类型写 MBR）。
7. 调用整盘 `byteio_flush`；失败时通过 `mkfs_format_outcome.failed_step` 报告失败步骤。格式化入口不关闭或调整调用方整盘 ByteIO，最后由 CLI 关闭插件实例并释放模块。

分区 API 保留两种使用方式。调用方持有的布局适合单独规划和检查，打开或写表时会按记录的请求重新规划并逐字段比对。连续格式化使用 `mkfs_partition_plan_prepare` 的计划句柄，仅规划一次。句柄返回的只读视图与私有规划结果分离，打开和写表都先核对实际容量及全部视图字段；视图被改动时返回布局错误。两条路径都只使用规划器生成的几何参数访问磁盘。

直接 C 调用入口位于 `mkfs/include/mkfs/`：`mkfs_format_disk` 编排整盘单分区格式化；`mkfs_partition_plan` / `mkfs_partition_open` / `mkfs_partition_close` / `mkfs_partition_write_table` 与 `mkfs_filesystem_format` 可分别链接和调用。核心状态为独立 `mkfs_status`，只在 CLI/插件边界显式映射为 `img_status`。最小内存整盘示例见 `mkfs/examples/minimal-format/`。

### 4.1 新建镜像（`--new`）

- 以 `MUST_CREATE` 和 `--new` 容量打开一次；不检查修复，忽略 `--repair` 和 `--yes`，不出现任何交互提示。
- 目标已存在返回 `ALREADY_EXISTS`；插件加载或打开失败直接报错退出。

### 4.2 已有镜像（未指定 `--new`）

插件 `open` 通过 `out_result.image_state` 返回本次打开状态。`mkfs` 不使用独立的检查接口，也不缓存上一次打开结果。

指定 `--repair` 时：

- 以 `OPEN_EXISTING | SAFE_REPAIR` 可写打开一次。
- 返回 `OK`（状态为 `CLEAN`，表示镜像原本干净或本次已完成修复）后，如果未指定 `--yes`，仍询问数据覆盖确认：`是否继续？此操作可能会造成文件原数据损坏或丢失 [y/n]: `；回答 `y` 后用同一 `img_instance` 的嵌入 ByteIO 格式化，回答 `n` 或输入结束返回 `ABORTED`，镜像保持“已修复但未格式化”的状态。
- 打开失败时直接报错退出，不重试，也不显示交互提示。

未指定 `--repair` 时：

- 先以 `OPEN_EXISTING` 可写打开一次，不带 `SAFE_REPAIR`；插件保证这次打开不写盘。
- 返回 `OK` 且状态为 `CLEAN`：直接使用返回的同一句柄，不重新打开。未指定 `--yes` 时询问数据覆盖确认 `是否继续？此操作可能会造成文件原数据损坏或丢失 [y/n]: `；回答 `y` 后格式化，回答 `n` 或输入结束返回 `ABORTED`，不修改镜像。
- 返回 `LAYOUT_ERROR` 且状态为 `REPAIRABLE`：交互询问修复提示 `检测到镜像可安全修复，是否先修复并继续？[y/n]: `。
  - 回答 `y`：以 `OPEN_EXISTING | SAFE_REPAIR` 可写重新打开一次；成功后状态为 `CLEAN`，再按是否指定 `--yes` 决定是否询问数据覆盖确认，同意后格式化同一句柄；重新打开失败直接报错退出，不重试。
  - 回答 `n` 或输入结束：返回 `ABORTED`，不修改镜像，也不进行第二次打开。
- 返回其他错误（`LAYOUT_ERROR + UNREPAIRABLE`、`UNSUPPORTED`、`NOT_FOUND`、I/O 或参数错误等）：直接报错退出，不显示修复或覆盖提示。带 `--repair` 时同样直接报错，不进入交互或重试。

`--yes` 只跳过数据覆盖确认，不授权修复：不带 `--repair` 时，即使指定 `--yes`，遇到 `LAYOUT_ERROR + REPAIRABLE` 仍先询问修复确认；回答 `y` 后才继续，且不再询问覆盖确认。

| 条件 | 首次打开 | 交互 | 后续 |
| --- | --- | --- | --- |
| `--new` | `MUST_CREATE` | 无 | 忽略 `--repair`、`--yes`，直接格式化 |
| 已有镜像 + `--repair` | `OPEN_EXISTING \| SAFE_REPAIR`，可写，一次 | 仅未 `--yes` 时询问覆盖确认 | 成功即格式化同一句柄；失败直接退出 |
| 已有镜像，无 `--repair`，`OK + CLEAN` | `OPEN_EXISTING`，可写，一次 | 仅未 `--yes` 时询问覆盖确认 | 直接格式化同一句柄，不重新打开 |
| 已有镜像，无 `--repair`，`LAYOUT_ERROR + REPAIRABLE` | `OPEN_EXISTING`，可写，一次 | 询问修复确认；`y` 后未 `--yes` 再询问覆盖确认 | `y` 以 `OPEN_EXISTING \| SAFE_REPAIR` 重新打开一次；`n`/EOF 返回 `ABORTED` |
| 已有镜像，其他错误 | `OPEN_EXISTING`（或 `--repair` 时为带 `SAFE_REPAIR`） | 无 | 直接报错退出 |

## 5. 错误处理规则

以下情况直接报错退出：

- 格式名含非法字符、为空或超长
- 目标文件已存在且指定了 `--new`
- 目标文件不存在且未指定 `--new`
- 目标文件大小没有按 `--sector-size` 对齐
- `NTFS` 的 `--sector-size` 不是 `512` 或 `4096`
- `NTFS` 的 `--new` 换算后的镜像文件小于 `64 MiB`（不计分区表和文件系统占用），或 `--new` 的 MiB 数乘 `1024 * 1024` 溢出

插件加载和打开失败返回可区分的状态，并在错误文本中写出实际插件文件名或插件返回状态：

- 插件文件不存在
- 动态加载失败
- 入口符号缺失
- ABI 版本不匹配
- 描述结构大小不匹配
- 扩展名声明非法
- 扩展名无匹配或冲突
- 插件 `open` 返回的业务错误，包括 `LAYOUT_ERROR` 配合 `UNREPAIRABLE` / `REPAIRABLE` 状态
- 修复确认回答 `n` 或输入结束，返回 `ABORTED`

## 6. 代码结构

当前 `mkfs/` 子项目固定拆分为：

```text
mkfs/
  include/img/        公开 SDK：img_instance、状态码、插件 ABI
  include/mkfs/       公开格式化接口：status、partition、filesystem、format
  src/
    common/           共享 mkfs_status 与字节/对齐工具
    cmd/              参数解析、交互确认、插件打开/退出码编排
    loader/           格式名检查、动态加载、ABI 与扩展名校验、模块保活
    partition/        GPT/MBR 规划、有界分区 ByteIO、分区表写入
    fs/               FAT16/FAT32/exFAT/NTFS 格式化
    format/           整盘格式化编排
  formats/
    raw/              产出 yumedisk-img.raw.dll/.so
    vdi/              产出 yumedisk-img.vdi.dll/.so
    vmdk/             产出 yumedisk-img.vmdk.dll/.so
    qcow2/            产出 yumedisk-img.qcow2.dll/.so
    common/           第一方插件的打开策略与跨平台文件操作
  examples/minimal-format/  最小 C 内存整盘格式化示例
  tests/              组件、加载器、SDK、插件、跨语言与迁移回归测试
```

层间职责划分固定为：

- `loader/discovery.c` 供 `AUTO` 和格式列表共用，`descriptor.c` 校验插件描述，`io.c` 管理插件实例包装与关闭，并把插件的 `img_open_result.image_state` 传回调用方。
- `loader` 只按可执行文件目录和固定命名约定加载插件；校验入口、ABI 2、结构大小和扩展名声明；负责模块生命周期，直到对应 `img_instance` 关闭才卸载模块。loader 保留管理包装（`image_state` / `resize` / `close`）并把插件嵌入的 ABI 1 `byteio` 描述符直接对外暴露，不再逐笔桥接字节读写；`resize` 成功后刷新整个 `byteio` 描述符（包含可能更换的上下文与回调），并在打开时校验描述符完整性。
- `cmd` 负责参数解析、交互确认、选择插件打开逻辑盘、调用整盘格式化编排、显示摘要和退出码，不包含布局或分区表规则。
- `partition` 独占 GPT/MBR 偏移映射与校验规则：规划不写盘；`mkfs_partition_plan_prepare` 生成不可变计划句柄，`mkfs_partition_open_planned` 与 `mkfs_partition_write_table_planned` 使用同一计划并拒绝与计划容量不符的实际整盘，正常格式化路径不重复重算规划字段；对外的可变 `mkfs_partition_layout` 入口（`mkfs_partition_open` / `mkfs_partition_write_table`）仍严格重算对比全部字段、范围、一致性与防篡改检查。`mkfs_partition_close` 释放映射上下文；分区 ByteIO 从零开始映射并继承底层只读与 `flush` 错误，通用 ByteIO 不增加 slice/close/resize/扇区概念。
- `fs` 只消费分区 ByteIO 与显式请求参数（逻辑扇区大小、起始 LBA、对齐），体积取分区 ByteIO `size_bytes`，拒绝截断 32 位隐藏扇区/偏移字段；模块不包含 `mkfs_options`、CLI、插件、分区类型或 `img_status` 依赖，也不调用分区组件。
- `format` 唯一负责整盘单分区格式化顺序与失败步骤：规划/校验/打开分区/格式化分区/释放分区上下文/写表/整盘 flush；`mkfs_format_disk` 保留内部单次规划简易入口，`mkfs_format_disk_with_plan` 接收调用方预检得到的不可变计划并校验请求几何与实际容量匹配；`mkfs_partition_write_table_planned` 的 MBR 类型来自 `mkfs_filesystem_result`。核心组件不依赖 `img_instance`、`mkfs-loader` 或 Media。
- 插件自己持有并关闭 `FILE*` / 句柄，`formats/common/` 统一校验打开标志、区分不存在与访问失败、排他创建文件，并提供 64 位定位、截断、持久化屏障、Windows UTF-8 路径打开和跨平台文本编码严格解码为 UTF-8。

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

- 命令行参数解析与交互确认，`--repair` / `-r` 直接修复可安全修复镜像，未带 `--repair` 时先无写入打开并按插件返回状态询问修复
- 自包含格式插件加载器与 `AUTO` 扩展名匹配，插件 ABI 2 通过 `img_open_result` 返回 `CLEAN` / `REPAIRABLE` / `UNREPAIRABLE`，`img_instance` 嵌入标准 ByteIO（`io.size_bytes` 为唯一公开容量）并以 `img_instance_resize` / `img_instance_image_state` / `img_instance_close` 管理实例
- `RAW` / `VDI` / `VMDK`（四种基础盘类型与父子差分盘） / `QCOW2`（v3 standalone 基础盘、zero/discard、resize、backing 链与外部快照 overlay）第一方插件
- `GPT/MBR` 分区布局、分区表写回和分区视图
- `FAT16` / `FAT32` / `exFAT` 快速格式化
- 最小可挂载 `NTFS 3.1` 快速格式化
- 分别可独立链接的 `mkfs-partition`、`mkfs-fs`、`mkfs-format` 静态组件，公开 C 接口 `mkfs_partition_*`（含不可变计划句柄与复用入口）、`mkfs_filesystem_format`、`mkfs_format_disk` / `mkfs_format_disk_with_plan`（整盘 ByteIO 由调用方持有，失败步骤可观察，CLI `--new` 在创建文件前完成布局预检，示例见 `examples/minimal-format/`）

当前已知限制：

- 只做快速格式化，不做整卷填充。
- 分区布局与文件系统支持范围以本文前述参数和策略为准。
- VDI 动态盘、固定盘和 RAW 逻辑容量 `resize` 已由插件实现；VDI 差分盘容量变化返回 `UNSUPPORTED`；`mkfs` 命令行当前没有已有镜像扩容选项。
- VDI 目标容量导致 `offset_data` 变化时 `resize` 返回 `UNSUPPORTED`，不搬移数据区。
- VMDK 当前支持 `monolithicSparse`、`monolithicFlat`、`twoGbMaxExtentSparse`、`twoGbMaxExtentFlat` 基础盘与父子差分盘（公开入口默认创建 `monolithicSparse` 基础盘，其余类型和子盘通过插件内部 options 创建，已有镜像自动识别父链）；普通打开始终执行 CHECK 检测，单副本 GD/GT 可修复时返回 `LAYOUT_ERROR + REPAIRABLE`，双副本损坏、冲突或结构错误返回 `LAYOUT_ERROR + UNREPAIRABLE`；可写 `SAFE_REPAIR` 执行单副本修复并在 split sparse 修复前预检全部 extent，父链只读不修复；`zeroed_grain`（version 2/GTE=1）通过插件内部选项 opt-in，默认创建仍是 version 1/flags 0x3。阶段 5 起公开 `img_instance_resize` 支持 `monolithicSparse` 基础盘与 `monolithicFlat` 基础盘 grow/shrink（差分盘同尺寸成功、尺寸变化 `UNSUPPORTED`；`twoGbMaxExtentSparse`/`twoGbMaxExtentFlat` 尺寸变化 `UNSUPPORTED`）；内部 API 支持 sparse 镜像 discard 和 `monolithicSparse` compact（不进入公开 SDK/CLI）；`streamOptimized`、COWD/`vmfsSparse`、seSparse、设备/RDM 等明确拒绝。
- QCOW2 当前支持 v3（compat=1.1）：standalone 基础盘与带 backing 链的外部快照 overlay。refcount 泄漏/过度引用在不带 `SAFE_REPAIR` 时返回 `LAYOUT_ERROR + REPAIRABLE`，`READ_ONLY | SAFE_REPAIR` 返回 `UNSUPPORTED + REPAIRABLE`，可写 `SAFE_REPAIR` 修复后返回 `OK + CLEAN`（等价 `qemu-img check -r leaks` 的 over-reference 下调，见 [QCOW2 插件](./qcow2.md) 2.9）；under-count、结构损坏和父盘泄漏不修复，归 `LAYOUT_ERROR + UNREPAIRABLE`。默认 64 KiB cluster（内部选项支持 512 B–2 MiB 的 2 的幂）、16-bit refcount、112 字节大端 header 和显式 END 扩展；打开时严格校验元数据与 refcount 一致性（含 zero-plain/zero-allocated descriptor、backing header 字段与 `BackingFormat` 扩展），支持未分配读零/有 backing 时回退读取 raw 或 v3 QCOW2 多级链（父盘只读、链最多 16 层并检测环路/重复文件）、写入分配、部分写（未分配 cluster 从 backing COW 拷贝背景）、跨 cluster 写、整/部分零写与 zero cluster（zero/discard 隔离 backing）、共享 cluster/L2 表 COW、内部 `discard_range`、`fill_range`、`flush`、只读打开和 standalone 基础盘 `img_instance_resize` grow/shrink（backing 镜像 resize 返回 `UNSUPPORTED`）；backing 路径采用以镜像目录为根的受限相对路径策略（拒绝绝对路径/盘符/UNC/设备/protocol/控制字符/`..`/符号链接与重解析点逃逸，错误不泄露宿主路径）；公开插件默认仍创建 standalone v3 基础盘，带 backing 的 overlay 通过插件内部 options 创建（写 `BackingFormat` 扩展 + END + backing 名，兼容 QEMU `qemu-img info --backing-chain`/`check`）；v2/v1、backing 缺失/未知格式、快照、bitmap、压缩、加密、extL2、external data、lazy/dirty/corrupt 等明确拒绝；compact/rebase/commit/stream 是外部工具或 QEMU block job 流程，不是 QCOW2 原生格式能力。阶段 3 边界见 [QCOW2 插件](./qcow2.md)。

## 9. 后续格式计划

- `tauri-client` 对除内置 `raw` 外的所有格式插件一视同仁：可执行文件同目录存在 `yumedisk-img.vhd.dll/.so`、`yumedisk-img.vhdx.dll/.so` 就加载并展示，不存在就不显示，不做额外过滤；`mkfs` 和 `server` 仍需要对应插件。
- 当前已完成与后续阶段：
  1. `VMDK`：阶段 1 已完成 `monolithicSparse`，阶段 2 已完成独立 descriptor + FLAT/SPARSE 多 extent，阶段 3 已完成父子差分盘，阶段 4 已完成完整校验/SAFE_REPAIR、`zeroed_grain` 与能力边界，阶段 5 已完成内部 discard/compact 与受限 resize；格式与工具链调研见 [VMDK 格式调研](./vmdk-research.md)；
  2. `QCOW2`：阶段 1 已完成 v3 standalone 基础盘与数据面，阶段 2 已完成 zero cluster 语义、内部 discard 与 standalone 基础盘 resize（grow/shrink），阶段 3 已完成 backing 链（v3 QCOW2/raw 父盘、严格路径策略、COW 回退）与内部 overlay 创建；阶段 4 的 internal snapshot/bitmap/压缩等后续评估；格式与工具链调研见 [QCOW2 格式调研](./qcow2-research.md)；
  3. `VHD`：尚未实现；先做 fixed/dynamic 基础盘，后续补差分盘；
  4. `VHDX`：尚未实现；元数据区域、BAT、日志和校验和复杂度最高，放在最后。
- 如果 `server` 近期需要 VHD/VHDX，可优先推进 `VHD`；`tauri-client` 的插件展示规则不因此改变。
- 当前可用格式为 `RAW`、`VDI`、`VMDK`（四种基础盘类型、父子差分盘、内部 discard/compact 与受限 resize）和 `QCOW2`（v3 standalone 基础盘、zero/discard、受限 resize、backing 链与外部快照 overlay）；VHD / VHDX 尚未实现。

挂载读写验证结果见 [mkfs 验证记录](../../validation/mkfs-verification.md)。
