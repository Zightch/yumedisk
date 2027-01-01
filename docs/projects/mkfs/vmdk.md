# VMDK 插件

格式范围与外部实现调研见 [VMDK 格式调研](./vmdk-research.md)。

## 1. 定位

`yumedisk-img.vmdk` 是 `mkfs` 的第一方格式插件，在 Windows 上产出 `yumedisk-img.vmdk.dll`，在 Linux 上产出 `yumedisk-img.vmdk.so`。

- 插件声明 `.vmdk` 扩展名，供 `--format vmdk` 和 `AUTO` 使用
- 插件自己打开、读写、刷盘和关闭 VMDK 宿主文件（descriptor、各 extent 文件与只读父链）
- 对上只暴露公开 `img_instance` 与其嵌入 `byteio`，不把 VMDK 头、descriptor、grain table 或 `FILE*` 交给 `mkfs`
- 插件源码在 `mkfs/formats/vmdk/`；文件操作复用 `mkfs/formats/common/`
- 格式专项信息和内部创建接口通过插件内部 `vmdk_api.h` 暴露，不进入公开 SDK

## 2. 当前范围（阶段 5：discard / compact / resize）

已支持四种基础盘类型、父子差分盘、完整元数据校验/安全修复、`zeroed_grain`（version 2 / GTE=1），以及内部 discard/compact 与受限 `resize`：

| createType | 文件布局 | 说明 |
| --- | --- | --- |
| `monolithicSparse` | 单个 `<name>.vmdk` | 内嵌 descriptor + 单个 VMDK4 sparse extent；公开 `open` 默认创建类型 |
| `monolithicFlat` | `<name>.vmdk` descriptor + `<name>-flat.vmdk` | 独立文本 descriptor + 单个 FLAT extent |
| `twoGbMaxExtentSparse` | `<name>.vmdk` descriptor + `<name>-s001.vmdk`、`-s002...` | 独立 descriptor + 多个 SPARSE extent；创建按 2047 MiB 切分，打开兼容外部 2048 MiB extent |
| `twoGbMaxExtentFlat` | `<name>.vmdk` descriptor + `<name>-f001.vmdk`、`-f002...` | 独立 descriptor + 多个 FLAT extent |

- 公开 `yumedisk_img_plugin_entry` 仍只按默认参数创建 `monolithicSparse` 基础盘；其他类型和子盘通过内部 `vmdk_open_with_options(path, open_flags, options, out_io)` 指定 `subformat`、`create_size_bytes`、`sector_size`、`split_size_bytes`、`zeroed_grain` 和父盘选项创建
- 打开已有镜像时统一自动识别：`KDMV` 文件按单文件 `monolithicSparse` 打开；文本 descriptor 文件按独立 descriptor 解析并打开其 extent；任意上述基础类型和子盘都可被公开 `open` 打开
- 子盘支持两条父链解析路线：
  - VMware/QEMU 风格：`parentCID != ffffffff` + `parentFileNameHint`（父盘可为任意已支持基础盘/多 extent 盘）
  - VirtualBox 7.x 风格：`parentCID=ffffffff`、无 `parentFileNameHint`、`ddb.uuid.parent` 非全零，通过子盘同目录只读扫描 `ddb.uuid.image` 匹配父盘；`ddb.uuid.parentmodification` 非零时同时校验父盘 `ddb.uuid.modification`
- 父链递归只读打开，支持多级；父盘 CID、DDB 父 UUID（及非零 `parentmodification`）、逻辑容量必须与子盘一致；父盘始终只读，子盘写入不会修改父盘内容或 CID
- 读取：子盘已分配 grain 读子盘；子盘 sparse GTE=0 递归读父盘（父盘也无数据读零）；GTE=1 仅在 sparse header `version>=2` 且 flags bit2（`zeroed_grain`）置位时合法，基础盘和子盘都读零且子盘不回退父盘；未启用 `zeroed_grain` 时出现 GTE=1 返回 `LAYOUT_ERROR`
- 写时复制（COW）：
  - 子盘未分配 grain 部分写：分配子 grain，先复制父盘对应完整逻辑 grain（父盘无数据补零），再写入修改区间
  - 子盘未分配 grain 整块写非零：直接分配新 grain 并写入，不复制父盘
  - 子盘未分配 grain 整块写零（`write_at` 或 `fill_range`）：未启用 `zeroed_grain` 时分配零初始化子 grain，GTE 不保留为 0；启用 `zeroed_grain` 时直接写 GTE=1（不分配、不扩展文件、不回退父盘）
  - 部分写零同样走 COW，其余字节保持父盘内容；已分配 grain（GTE>1）写零原地写入，不改变 GTE
  - 已分配 GTE=1 的 grain 上：全零/部分零写保持 GTE=1 不分配；任一非零写分配零基 grain（不读父盘），再写入修改区间
  - `fill_range`、跨 grain、跨 extent 读写沿用同一 COW 语义
- `zeroed_grain`（内部 opt-in）：`vmdk_open_options.zeroed_grain=1` 创建 SPARSE extent 时写 sparse header `version=2`、`flags=0x7`（newline detect + 冗余 GD/GT + zeroed grain）；仅支持 sparse 子格式，flat 子格式或非 0/1 值返回 `INVALID_ARGUMENT`。默认公开创建仍保持 `version=1`、`flags=0x3`，与 VirtualBox 7.2 兼容；VirtualBox 7.2 未实现 GTE=1 的零 grain 语义，本地样本会被判为 invalid，因此开启 `zeroed_grain` 的镜像不纳入 VirtualBox 验证链（仅保证 QEMU/VMware 侧语义）。打开已有镜像时按 sparse header 自动识别 `zeroed_grain`，不依赖创建选项
- 子盘 CID 语义：子盘首次实际写入（`write_at`/`fill_range` 成功）后生成新随机 `CID`，就地更新子 descriptor（嵌入式 descriptor 写回 sparse 文件 descriptor 区，独立 descriptor 写回 descriptor 文件，保留原有字节长度与填充），并持久化；父盘 CID 不会被修改
- 创建子盘内部 API：`vmdk_open_options` 增加 `create_parent_path` 与 `create_parent_link_type`（`VMDK_PARENT_LINK_QEMU_VMWARE` 默认：`parentCID` + 相对 `parentFileNameHint` + DDB UUID 字段；`VMDK_PARENT_LINK_VIRTUALBOX`：`parentCID=ffffffff`、无 hint、DDB UUID 父字段）；`create_size_bytes=0` 时继承父盘容量，非零必须与父盘相等；只支持创建 `monolithicSparse` 子盘，其他子格式返回 `UNSUPPORTED`
- 创建子盘时父盘路径是受信任的内部参数，打开为只读；写入子 descriptor 的 `parentFileNameHint` 只允许落在子盘所在目录树内的相对路径（VirtualBox 风格要求父盘与子盘同目录），否则返回 `LAYOUT_ERROR`
- `vmdk_file_get_info` 返回类型、容量、CID/parentCID、extent 数、首个 sparse extent 的头字段和全部 sparse extent 累加的 grain/GT/已分配 grain 计数；`host_size_bytes` 为所有数据 extent 宿主文件大小之和
- 内部 discard/compact/resize（阶段 5，详见 3.9）：
  - `vmdk_file_discard_range(io, offset, length)`（`vmdk_api.h`）：全部 extent 为 SPARSE 的 `monolithicSparse` 基础盘/子盘和 `twoGbMaxExtentSparse` 基础盘/子盘可用；`monolithicFlat`、`twoGbMaxExtentFlat` 等非 sparse 类型返回 `UNSUPPORTED`；只读打开返回 `UNSUPPORTED`；字节级范围，越界返回 `INVALID_ARGUMENT`
  - `vmdk_file_compact(io, result)`（`vmdk_api.h`）：仅 `monolithicSparse` 基础盘/子盘；其他子格式、只读打开返回 `UNSUPPORTED`；同目录临时文件重建、flush 后替换原路径，释放全零/可回收 grain 并缩小宿主文件，保留 descriptor/CID/父链/容量/逻辑内容
  - 公开 `img_instance_resize`：`monolithicSparse` 基础盘 grow/shrink；`monolithicFlat` 基础盘 grow/shrink；差分盘只有 `target == current` 返回成功，任何尺寸变化返回 `UNSUPPORTED`；`twoGbMaxExtentSparse` / `twoGbMaxExtentFlat` 只有同尺寸返回成功，尺寸变化返回 `UNSUPPORTED`；目标容量非零且 512 对齐，否则 `INVALID_ARGUMENT`；只读打开返回 `UNSUPPORTED`；失败保持原逻辑容量、已有数据与 `size_bytes`
- VMDK4 sparse extent：头、主/冗余 GD/GT、64 KiB 默认 grain、512 项 GT；每个 extent 独立校验
- FLAT extent：文件存在且覆盖 `offset*512 + size*512`；支持可选 descriptor offset；读写、fill、flush、关闭
- SPARSE extent：复用 VMDK4 sparse 元数据和 GTE 逻辑；split extent 的 `descriptorOffset` 为 `0`（VirtualBox 风格）或保留 descriptor 区（QEMU 风格，通常 `1`/20 扇区，不解析其中文本）均可打开
- 逻辑盘按 extent 顺序拼接；`read_at`、`write_at`、`fill_range` 按 logical offset 路由到 extent，支持跨 extent 边界分段读写/fill
- `flush` 刷全部 extent 的持久化屏障；`close` 释放全部宿主文件句柄、父链句柄和元数据内存
- `READ_ONLY`：允许子盘和父盘只读打开与读取，写、`fill_range`、`resize` 返回 `UNSUPPORTED`
- 创建前预检所有目标文件（descriptor 和全部 extent）不存在；使用排他创建；任一目标已存在返回 `ALREADY_EXISTS`，不删除/截断预先存在的文件（包括孤立 extent）；创建失败只清理本次创建的文件，预存在的空主文件恢复为 0 字节；子盘创建失败同时关闭已打开的父链
- `ALLOW_CREATE` / `OPEN_EXISTING` / `MUST_CREATE` 语义沿用公共文件打开流程；已有非空镜像用 `ALLOW_CREATE` 打开时不检查创建参数
- 普通打开（不带可写 `SAFE_REPAIR`，含 `READ_ONLY` 和 `READ_ONLY | SAFE_REPAIR`）始终执行完整 CHECK 检测，并通过 `img_open_result.image_state` 返回 `CLEAN` / `REPAIRABLE` / `UNREPAIRABLE`；只有可写 `SAFE_REPAIR` 才执行单副本修复；普通打开零写入；父链只读不修复
- `MUST_CREATE | SAFE_REPAIR` 由公共 `validate_open_flags` 统一返回 `UNSUPPORTED + UNKNOWN`，不创建文件
- 512 字节扇区；内部选项和公开 `open` 收到非 `0` 且非 `512` 的 `sector_size` 返回 `UNSUPPORTED`，不创建或修改文件

当前不做（返回明确的 `UNSUPPORTED` 或布局错误）：

- `changeTrackPath` / CBT、`streamOptimized`（version 3 / compressed / markers / footer，仅识别并拒绝）、COWD / `vmfsSparse`、seSparse、`VMFS` / `ZERO` / `VMFSSPARSE` / `SESPARSE` / RDM / 设备类 createType 等 extent 或 createType
- 独立 descriptor 的 `createType="monolithicSparse"`（monolithicSparse 仅支持单文件内嵌 descriptor）
- 非 `monolithicSparse` 子盘创建（返回 `UNSUPPORTED`）
- extent Access 为 `RDONLY` / `NOACCESS`
- `twoGbMaxExtentSparse` / `twoGbMaxExtentFlat` 的容量变化 resize（返回 `UNSUPPORTED`；同尺寸成功）、差分盘容量变化 resize（返回 `UNSUPPORTED`）
- 非 `monolithicSparse` 的 compact、非 SPARSE 分区的 discard（返回 `UNSUPPORTED`；不静默 no-op）
- 父盘 hint 中的绝对路径、盘符、设备路径与逃出子盘目录树的 `..`（安全策略有意收紧，见 3.5）

## 3. 格式规则

### 3.1 VMDK4 sparse extent 头

文件从 512 字节的 `SparseExtentHeader` 开始，全部为小端：

| 偏移 | 字段 | 当前约定 |
| --- | --- | --- |
| 0 | `magicNumber` | `KDMV`（小端 `0x564d444b`） |
| 4 | `version` | 打开支持 1/2（version 1 不允许 flags bit2；version 2 可带或不带 bit2）；3 识别为 streamOptimized 返回 `UNSUPPORTED`；其他返回 `LAYOUT_ERROR` |
| 8 | `flags` | bit0 newline detect、bit1 冗余 GD/GT、bit2 zeroed-grain（仅 version>=2 合法）；bit16 compressed、bit17 markers 及其他未知位返回 `UNSUPPORTED` |
| 12 | `capacity` | extent 容量（扇区）；必须非零且与 descriptor extent 大小严格一致 |
| 20 | `grainSize` | 2 的幂，16 到 `0x200000` 扇区；默认 128（64 KiB） |
| 28 | `descriptorOffset` | 主文件必须非零且不小于 1；extent 文件为 0（无 descriptor 区）或非零且与 `descriptorSize` 组成合法的保留区，不得与 GD/GT/数据区重叠；extent 内嵌文本不解析 |
| 36 | `descriptorSize` | 主文件非零且不超过 1 MiB；extent 文件与 `descriptorOffset` 同时为 0，或同为主文件规则 |
| 44 | `numGTEsPerGT` | 本阶段要求 512 |
| 48 | `rgdOffset` | 冗余 GD 扇区偏移；`flags` bit1 置位时必须有效 |
| 56 | `gdOffset` | 主 GD 扇区偏移 |
| 64 | `overHead` | 按首 grain 扇区偏移校验：非零、按 grainSize 对齐、覆盖全部元数据且在宿主文件范围内 |
| 72 | `uncleanShutdown` | 创建写 0；打开只读取，不据此做恢复 |
| 73 | newline 检测字符 | 创建写 `0x0a 0x20 0x0d 0x0a` |
| 77 | `compressAlgorithm` | 创建写 0；compressed 特性本身已拒绝 |

### 3.2 Descriptor

descriptor 为文本，大小写不敏感，允许 UTF-8 BOM、空行、`#` 注释、LF/CRLF；支持的值可加双引号；末尾允许尾随空白或 NUL 填充（QEMU 5.2 独立 descriptor 固定 10240 字节，最后一行后以空格或 `0x00` 填充且无换行；只裁剪尾部，正文中间若 NUL 后仍有非零内容仍拒绝）；真正的超长内容行仍按 4096 字节行上限拒绝。打开时要求：

- 必需字段恰好一次：`version`、`CID`、`parentCID`、`createType`
- `version` 必须为 1，其他值返回 `UNSUPPORTED`
- `CID` 必须是 1–8 位十六进制（QEMU 可能省略前导零）且不能是 `ffffffff`
- `parentCID` 可为 `ffffffff`（无父）或父盘 CID
- `encoding` 值必须为 `[A-Za-z0-9-_]+`，解析时统一转小写并映射到唯一编码枚举；白名单及别名：
  - `utf-8`：`utf8`
  - `gbk`：`cp936`、`windows-936`、`ms936`
  - `big5`：`windows-950`
  - `shift_jis`：`shift-jis`、`sjis`、`cp932`、`windows-932`、`windows-31j`
  - `windows-1252`：`cp1252`、`windows1252`、`windows_1252`
  - `ascii`：`us-ascii`
  - 其他名称（含 `gb18030`、`gb2312`、`euc-jp`、`euc-kr`、`iso-8859-*`、`windows-1251`、`utf-7`、`utf-16`/`utf-16le`/`utf-16be`、动态 `cpNNNN`/`windows-NNNN`）返回 `UNSUPPORTED`
- `encoding` 缺失或为空时按严格 UTF-8 解码（纯 ASCII 也是 UTF-8）；显式声明时按枚举对应编码严格解码整份 descriptor（Windows 使用 `MultiByteToWideChar` / `WideCharToMultiByte`，Linux 使用 `iconv`）。非法字节序列返回 `UNSUPPORTED`，不做自动字符集猜测；解码成功后 descriptor 各字段（含 extent 与父盘文件名）按 UTF-8 正常解析和使用
- 一个或多个 extent 行，每行 `RW <sectors> <TYPE> "<filename>" [offset]`
  - 只接受 `RW`；`RDONLY` / `NOACCESS` 返回 `UNSUPPORTED`
  - 未知 extent 类型返回 `LAYOUT_ERROR`；已知不支持类型（`ZERO`、`VMFS`、`VMFSSPARSE`、`SESPARSE`、`VMFSRDM`、`VMFSRAW`）返回 `UNSUPPORTED`
  - `SPARSE` extent 不允许带 offset 字段；`FLAT` 可带 offset，缺省为 0
  - extent 大小非零且为 64 位十进制；所有 extent 大小求和不得溢出，逻辑容量即总和乘以 512
  - `monolithicSparse` 内嵌 descriptor 要求恰好一个 `SPARSE` extent，大小等于 sparse 头 `capacity`
  - 独立 descriptor：
    - `createType="monolithicFlat"`：恰好一个 `FLAT` extent
    - `createType="twoGbMaxExtentSparse"`（兼容打开别名 `2GbMaxExtentSparse`）：一个或多个 `SPARSE` extent
    - `createType="twoGbMaxExtentFlat"`（兼容打开别名 `2GbMaxExtentFlat`）：一个或多个 `FLAT` extent
    - 其他 createType（含 `monolithicSparse`、`streamOptimized`、`vmfsSparse`、`seSparse`、`vmfs`、`fullDevice`、未知类型）返回 `UNSUPPORTED`
    - createType 与 extent 类型不匹配（如 flat 类型中出现 `SPARSE`）返回 `LAYOUT_ERROR`
- 路径安全策略（独立 descriptor 与父盘 hint 共用）：
  - 相对路径按 descriptor 所在目录解析；保留 descriptor 中的实际大小写拼写，不强制大小写
  - 拒绝绝对路径（`/`、`\` 开头、盘符 `C:`）、设备路径、任何含 `:` 的分量、控制字符、空分量/尾部分隔符、Windows 保留设备名
  - 允许目录内子路径；`.` 被规范化为空，`..` 只允许不越出 descriptor 目录树（越界返回 `LAYOUT_ERROR`）
  - 重复指向同一规范化路径、类型、offset、size 的 extent 元组返回 `LAYOUT_ERROR`（Windows 下路径比较大小写不敏感）
- `monolithicSparse` 的文件名不要求与当前打开路径一致，便于移动后的镜像继续打开
- DDB 已知字段：`ddb.adapterType`、`ddb.geometry.cylinders/heads/sectors`、`ddb.virtualHWVersion`、`ddb.toolsVersion`、`ddb.uuid.image/parent/modification/parentmodification`；UUID 接受带连字符和 32 位十六进制形式；数值非法或 UUID 格式非法返回 `LAYOUT_ERROR`；未知 DDB 键忽略，未知顶层键返回 `LAYOUT_ERROR`
- `parentFileNameHint` 可选；出现时非空、无 NUL/控制字符；`changeTrackPath` 返回 `UNSUPPORTED`

创建时：

- `monolithicSparse` 的内嵌 descriptor 位于 sector 1 起 20 个扇区，内容包含 `version=1`、`encoding="UTF-8"`、随机 `CID`（避开 `ffffffff`）、`parentCID`（基础盘 `ffffffff`）、`createType="monolithicSparse"`、必要时 `parentFileNameHint="<相对路径>"`、`RW <capacity> SPARSE "<basename>"`
- 其他类型写独立文本 descriptor 文件，包含对应 `createType`、按逻辑顺序的 extent 行（`SPARSE` 不带 offset；`FLAT` 写 `0`）、`CID`/`parentCID` 和 DDB
- DDB：`adapterType="ide"`、`virtualHWVersion="4"`、`toolsVersion="2147483647"`、按容量计算的 `geometry.cylinders` 与固定 heads=16 / sectors=63、随机 `ddb.uuid.image`；基础盘 parent/modification/parentmodification UUID 写全零；子盘按父盘写入 `ddb.uuid.parent`（父盘 `ddb.uuid.image` 非零时）和 `ddb.uuid.parentmodification`（父盘 `ddb.uuid.modification` 非零时）
- 文件名模式：`monolithicFlat` 为 `<stem>-flat.vmdk`；split sparse 为 `<stem>-s001.vmdk`；split flat 为 `<stem>-f001.vmdk`；`<stem>` 为 descriptor 路径 basename 去掉 `.vmdk` 后缀（大小写不敏感）

### 3.3 创建布局

默认参数：

| 参数 | 默认值 |
| --- | --- |
| 公开创建类型 | `monolithicSparse` |
| descriptor version | 1 |
| sparse header version | 1（默认）；内部选项 `zeroed_grain=1` 时为 2 |
| flags | `0x00000003`（newline detect + 冗余 GD/GT）；`zeroed_grain=1` 时为 `0x00000007` |
| grain size | 128 扇区（64 KiB） |
| numGTEsPerGT | 512（每张 GT 4 个扇区） |
| split 逻辑 extent 上限 | 2047 MiB（`4192256` 扇区）；打开接受外部 2048 MiB（`4194304` 扇区） |
| `overHead` / 首 grain | 元数据结束后向上对齐到 grain 边界 |
| 初始文件大小 | sparse extent 为 `overHead * 512` 字节（不预分配数据 grain）；FLAT extent 为 extent 逻辑大小（全零） |

布局公式：

```text
grain_count = ceil(extent_sectors / grain_size)
gt_count    = ceil(grain_count / 512)
gd_sectors  = ceil(gt_count * 4 / 512)，至少 1
gt_sectors  = 4
metadata_start = 21 (内嵌 descriptor：1 header + 20 descriptor)
               = 1  (无 descriptor 区的独立 sparse extent)
rgdOffset   = metadata_start
rgtOffset   = rgdOffset + gd_sectors
gdOffset    = rgtOffset + gt_count * gt_sectors
gtOffset    = gdOffset + gd_sectors
metadata_end = gtOffset + gt_count * gt_sectors
grain_offset = align_up(metadata_end, grain_size)
```

- `monolithicSparse`：`metadata_start=21`，`descriptorOffset=1`、`descriptorSize=20`，与 QEMU / VirtualBox 常规样本一致；例如 64 MiB（131072 扇区）`rgdOffset=21`、`gdOffset=30`、`overHead=128`
- `twoGbMaxExtentSparse` 创建：每个 extent 独立合法 VMDK4 sparse，`descriptorOffset=0`、`descriptorSize=0`、`metadata_start=1`；例如 2047 MiB extent（4192256 扇区）`rgdOffset=1`、`gdOffset=258`、`overHead=640`
- 打开外部 sparse extent 时兼容 `descriptorOffset=0/descriptorSize=0`（VirtualBox Split2G 布局）和 `descriptorOffset=1/descriptorSize=20` 的保留 descriptor 区（QEMU 布局）；两种布局的 GD/GT/GTE 都按各自头部偏移严格校验
- FLAT extent 文件逻辑大小等于 descriptor 中 extent 大小；`monolithicFlat` 与 split flat 初始全零
- split 类型（容量小于 split 大小）只创建一个 extent，文件名仍为 `-s001.vmdk` / `-f001.vmdk`

### 3.4 读写与稀疏语义

- 逻辑盘容量为全部 extent 大小之和；`read_at` / `write_at` / `fill_range` 按 logical offset 定位 extent 并分段处理跨 extent 边界请求；off-by-one/越界返回 `INVALID_ARGUMENT`
- FLAT extent：读写/fill 直接映射到宿主文件 `flat_offset_bytes + local_offset`；不改变文件大小
- SPARSE extent：
  - GTE=0：未分配；基础盘读取返回零，差分子盘递归读取父盘（父盘也无数据则为零）
  - GTE=1：仅在 `version>=2` 且 flags bit2 置位（`zeroed_grain`）时合法；基础盘和子盘都读零，**子盘不回退父盘**；未启用时出现按 `LAYOUT_ERROR` 拒绝
  - GTE>1：必须是 grain 大小对齐的扇区偏移，位于数据区且宿主文件覆盖完整 grain，否则 `LAYOUT_ERROR`
  - 重复 GTE、越过逻辑 grain 数的非零 GTE、指向元数据/descriptor/GD/GT 的 GTE 按 `LAYOUT_ERROR` 拒绝
  - 写入未分配 grain：
    - 基础盘或整块写：在所属 extent 宿主文件末尾按 grain 对齐追加完整 grain，部分写先补零再写入，最后写 GTE（主 GT + 冗余 GT，若启用）
    - 启用 `zeroed_grain` 且整块写零：直接写 GTE=1（主 GT + 冗余 GT），不分配、不扩展宿主文件
    - 子盘部分写（非整 grain）：先分配新 grain，按逻辑偏移从父盘复制完整 grain（父盘无数据补零），再写入修改区间，最后发布 GTE
    - 子盘整块写（非零或零）直接分配并完整写入/填充该 grain，不复制父盘；启用 `zeroed_grain` 时整块零写改为 GTE=1
  - 写入已分配 grain：GTE>1 直接修改数据，不改变 GTE；GTE=1 上全零/部分零写保持 GTE=1，非零写分配零基新 grain（不读取父盘）后写入
  - 每个 extent 独立维护 GD/GT、已分配 grain 和追加位置
- 子盘写入成功后若为当前会话首次实际写入，更新子 descriptor 的 `CID`（保留 descriptor 其它字段、格式和填充）并同步；`descriptor` 写回失败时上下文标记为不可继续写，后续写返回 `IO_ERROR`
- `fill_range` 复用同一套 extent 读写/分配/COW 语义；`value=0` 也按普通写零处理，不等价于 discard
- `flush` 刷全部 extent 的持久化屏障；打开只读文件时只做缓冲刷出
- `close` 关闭全部 extent 句柄、父链句柄并释放 GD/GT/数组；打开任一 extent 或父盘失败时关闭已打开的部分

### 3.5 父子差分盘

**子盘判定**（满足任一即按子盘处理，禁止静默降级为基础盘）：

1. `parentCID != ffffffff`
2. `parentFileNameHint` 非空
3. `ddb.uuid.parent` 非全零
4. `changeTrackPath` 出现（本插件返回 `UNSUPPORTED`）

若都不满足则为无父基础盘。

**父盘定位与校验顺序**：

1. 有 `parentFileNameHint`：按 descriptor 所在目录（`monolithicSparse` 为镜像文件所在目录，独立 descriptor 为 descriptor 所在目录）解析相对路径，遵守 3.2 的安全策略；父盘文件缺失返回 `NOT_FOUND`；路径非法/逃逸返回 `LAYOUT_ERROR`
2. 没有 hint 但有非零 `ddb.uuid.parent`：只读枚举子盘同目录下的 `.vmdk` 普通文件，解析候选 descriptor（支持内嵌 `KDMV` 与独立文本 descriptor，QEMU 填充与 VirtualBox 紧凑格式均可），按 `ddb.uuid.image == ddb.uuid.parent` 唯一匹配；`ddb.uuid.parentmodification` 非零时要求候选 `ddb.uuid.modification` 相等；无候选返回 `NOT_FOUND`，候选存在但修改 UUID 不匹配、多个匹配候选（未要求修改 UUID 时多于一个匹配）返回 `LAYOUT_ERROR`
3. 只有 `parentCID`、没有 hint 也没有指向父盘的 DDB UUID：无法定位父盘，返回 `NOT_FOUND`
4. 仅有 hint 且 `parentCID=ffffffff` 且无非零 DDB 父 UUID：无法验证父盘内容身份，返回 `LAYOUT_ERROR`
5. 上述定位后检查规范化路径是否指向当前盘或任一祖先（含大小写差异、`./`、`..`、`/` 与 `\` 规范化）→ 环或自引用返回 `LAYOUT_ERROR`；父链深度上限 64 个 link（当前盘计第 1 层，超过返回 `LAYOUT_ERROR`）
6. 父盘始终以只读方式递归打开；父链任一环节 `UNSUPPORTED` 传播为 `UNSUPPORTED`，布局错误传播为 `LAYOUT_ERROR`，文件读取失败映射 `IO_ERROR`
7. 父盘逻辑容量必须等于子盘（按 `size_bytes` / `capacity_sectors` 严格相等），否则 `LAYOUT_ERROR`
8. 身份校验：`parentCID != ffffffff` 时要求父盘 `CID == parentCID`；`ddb.uuid.parent` 非零时要求父盘 `ddb.uuid.image` 相等；`ddb.uuid.parentmodification` 非零时要求父盘 `ddb.uuid.modification` 相等；不匹配返回 `LAYOUT_ERROR`
9. 父盘可以是任意已支持 subformat（`monolithicSparse`、`monolithicFlat`、`twoGbMaxExtentSparse`、`twoGbMaxExtentFlat`），也可以自身是子盘（多级链）；父盘链同样执行上述定位、安全、环与容量校验

**打开子盘的语义**：子盘本身可以是已支持的 sparse/flat 子格式；读取与写入按 3.4 的 per-extent 语义处理。父盘不写入、不更新 CID；子盘只读打开允许读取父链。普通打开子盘执行 CHECK 检测并返回子盘的 `CLEAN` / `REPAIRABLE` / `UNREPAIRABLE`；子盘 `SAFE_REPAIR` 只校验并修复子盘自己的 extent 文件，父链始终只读且不修复。子盘 discard 与 compact 不修改父盘；子盘任何容量变化 resize 返回 `UNSUPPORTED`。

### 3.7 完整校验与 `SAFE_REPAIR`

- 内部接口 `vmdk_file_check_and_repair(io, flags, result)`（`vmdk_api.h`，不进入公开 SDK）：
  - `flags=0` 只做 CHECK 检测，可修复损坏返回 `LAYOUT_ERROR`，不写文件；
  - `flags=VMDK_REPAIR_SAFE` 执行可证明的单副本修复并 flush 后再返回成功；
  - 未知 flags 返回 `INVALID_ARGUMENT`；`result` 可为空，否则返回检查/修复的 extent 数、GD/GT 副本修复计数和已分配 grain 数。
- 公开 `open` 对已有镜像始终执行 CHECK 检测：
  - 不带可写 `SAFE_REPAIR`（普通打开、`READ_ONLY`、`READ_ONLY | SAFE_REPAIR`）：在打开每个 sparse extent 并解析 header/layout 后、正式加载元数据前执行 CHECK；干净镜像返回 `OK + CLEAN` 且不改文件；可修复的单副本 GD/GT 损坏返回 `LAYOUT_ERROR + REPAIRABLE`，不写文件、不返回有效 `img_instance`；`READ_ONLY | SAFE_REPAIR` 遇到可修复损坏返回 `UNSUPPORTED + REPAIRABLE`，不写文件；不可修复损坏返回 `LAYOUT_ERROR + UNREPAIRABLE`，不写文件。
  - 可写 `SAFE_REPAIR`：先完成结构校验；split sparse 在第一次修复写入前先对全部 extent 做 CHECK 预检，任一 extent 出现不可修复损坏、不支持特性或缺失文件时直接返回对应错误，已打开文件保持原样；随后执行安全修复、flush，并在使用镜像前重新加载元数据，成功返回 `OK + CLEAN`。
  - 不支持的特性或版本返回 `UNSUPPORTED + UNKNOWN`；文件不存在、I/O 或参数错误返回既有状态和 `UNKNOWN`。
- 完整校验覆盖每个 sparse extent 的主/冗余 GD、每张主/冗余 GT 和全部 GTE：
  - 校验 GD 条目范围、与 header/descriptor/GD/RGD 区域不重叠、GD 内 GT 区间互不重叠；冗余存在时两套 GT 区间不得交叉重叠（修复后两份 GD 指向同一套合法 GT 的共享映射除外）
  - 校验 GTE：0 未分配；1 需 `zeroed_grain`；>1 必须对齐、位于数据区、不超出宿主文件长度；重复 GTE、越过逻辑 grain 数的非零 GTE 均判为非法
  - 宿主文件截断导致已分配 grain 不完整、GT 指向元数据区、GT 越界/重叠等均按 `LAYOUT_ERROR` 确定性失败
- 仅执行以下可证明修复：
  - 主/冗余 GD 中恰有一份结构非法、另一份结构合法且其 GT 内容完整合法：把合法 GD 目录条目复制到损坏的 GD 区域
  - 主/冗余 GD 均结构合法时，GT 内容一侧完整合法、另一侧非法：把合法侧的 GT 副本逐张复制到非法侧对应位置（只写内容不同的 GT）
  - 两份 GD 结构都非法、两份 GT 内容都非法、或两份 GT 都合法但内容不同（VMDK 没有 generation/checksum，无法判定新旧）→ `LAYOUT_ERROR + UNREPAIRABLE`，不修改文件
  - descriptor / header / 父链 / 容量 / extent 缺失等问题不猜修：返回原有确定错误（如 `LAYOUT_ERROR + UNREPAIRABLE`、`UNSUPPORTED + UNKNOWN`、`NOT_FOUND + UNKNOWN`），不修改文件
- 修复写入在全部校验通过和计划确定后执行，写入合法副本到损坏副本区域（不覆盖合法副本），完成后 `flush`；失败返回错误且不破坏仍然合法的副本。修复后的 GD 共享映射由 `vmdk_sparse_load_metadata` 接受并重新加载。
- 父链只读打开，不执行修复；子盘 `SAFE_REPAIR` 只检查和修复子盘自己的 extent，父盘文件始终不被修改。子盘 extent 的安全修复在父链解析之前执行；若修复完成后父链解析或身份校验失败，已修复的子盘元数据会保留，打开返回对应错误。
- 公开 `MUST_CREATE | SAFE_REPAIR` 由公共 `validate_open_flags` 统一返回 `UNSUPPORTED + UNKNOWN`，不创建文件（`SAFE_REPAIR` 仅用于已有镜像）。

### 3.8 能力边界

- `streamOptimized`：sparse header version 3、flags compressed（bit16）/markers（bit17）、descriptor `createType="streamOptimized"` 均识别为合法但不支持，返回 `UNSUPPORTED`；不创建、不写入，也不实现 footer/marker 只读路径。
- COWD / `vmfsSparse`：`COWD` magic 与 `createType="vmfsSparse"`、extent `VMFSSPARSE` 返回 `UNSUPPORTED`。
- seSparse、`VMFS`/`ZERO` extent、`VMFSRDM`/`VMFSRAW` extent、设备/RDM 类 createType（`fullDevice`、`partitionedDevice`、`vmfsRaw`、`vmfsRdm` 等）返回 `UNSUPPORTED`。
- 未知 extent 类型、未知 header version（0、>3）、错误 magic、损坏布局返回 `LAYOUT_ERROR`。

**创建子盘（内部 API）**：

`vmdk_open_options` 新增字段：

| 字段 | 说明 |
| --- | --- |
| `create_parent_path` | 非空时创建子盘；父盘由内部 API 作为受信任路径只读打开；为空表示基础盘 |
| `create_parent_link_type` | `VMDK_PARENT_LINK_QEMU_VMWARE`（0，默认）或 `VMDK_PARENT_LINK_VIRTUALBOX`（1） |

- 仅支持创建 `monolithicSparse` 子盘；其他 `subformat` 搭配父盘返回 `UNSUPPORTED`；非法 link type 返回 `INVALID_ARGUMENT`
- `create_size_bytes=0` 继承父盘容量；非零必须等于父盘容量，否则 `LAYOUT_ERROR`；父盘缺失 `NOT_FOUND`；创建失败不留下新建文件并关闭已打开父链，预存在目标返回 `ALREADY_EXISTS` 且不修改
- `VMDK_PARENT_LINK_QEMU_VMWARE`：写 `parentCID=父 CID` 和相对 `parentFileNameHint`；父盘必须位于子盘所在目录树内（否则 `LAYOUT_ERROR`），hint 生成后会用打开时的同一相对路径策略复验
- `VMDK_PARENT_LINK_VIRTUALBOX`：写 `parentCID=ffffffff`、不写 `parentFileNameHint`、要求父盘有非零 `ddb.uuid.image`，父盘必须与子盘同目录（同目录扫描规则），否则 `LAYOUT_ERROR`
- 两种风格都写子盘自己的随机 `ddb.uuid.image`，并在父盘有对应 UUID 时写 `ddb.uuid.parent` 和 `ddb.uuid.parentmodification`
- 子盘创建成功后内存中直接挂接已打开只读父链，首次写入即可按 COW 读取父盘；重新打开时按上述父链解析规则重新定位父盘

### 3.6 打开校验与错误映射

下表未单独注明状态的行按 ABI 2 矩阵补充：`LAYOUT_ERROR` 配 `UNREPAIRABLE`，其余错误状态配 `UNKNOWN`；可修复单副本损坏单独列出。

| 条件 | 返回 |
| --- | --- |
| 空文件、文件小于 4 字节、未知魔数、非扇区对齐的 sparse 文件、截断 header/descriptor/metadata/grain | `LAYOUT_ERROR` |
| COWD 魔数、createType 非支持集合、descriptor version 非 1、`changeTrackPath`、不支持的特性 flags、`RDONLY`/`NOACCESS`、已知不支持的 extent 类型、非 `monolithicSparse` 子盘创建 | `UNSUPPORTED` |
| 主文件缺内嵌 descriptor（`descriptorOffset=0`）、descriptor/header 容量不一致、extent 容量与 descriptor 不一致、grain/numGTEsPerGT/offset/overHead 非法 | `LAYOUT_ERROR` |
| descriptor 缺必需字段/重复字段/语法错误/CID 非法/DDB 数值或 UUID 非法、未闭合引号、descriptor NUL 后存在非零字节 | `LAYOUT_ERROR` |
| 独立 descriptor 的 createType 与 extent 类型不匹配、类型未知、路径绝对/设备/越界/尾分隔符、重复 extent 元组、总容量溢出 | `LAYOUT_ERROR` |
| GD/GT 越界、重叠、重复、指向 header/descriptor/GD/GT/数据区、GD 条目为 0 | `LAYOUT_ERROR` |
| GTE 非法（未启用 `zeroed_grain` 时的 1、未对齐、指向元数据、越界、截断、重复） | `LAYOUT_ERROR` |
| 普通打开（不带可写 `SAFE_REPAIR`）遇到可修复单副本 GD/GT 损坏 | `LAYOUT_ERROR + REPAIRABLE`（不修改文件） |
| `READ_ONLY \| SAFE_REPAIR` 遇到可修复单副本 GD/GT 损坏 | `UNSUPPORTED + REPAIRABLE`（不修改文件） |
| 可写 `SAFE_REPAIR` 修复成功（含 split sparse 预检通过后） | `OK + CLEAN`（修复并 flush） |
| 普通打开或 `SAFE_REPAIR` 遇到两份 GD/GT 均损坏、两份都合法但内容冲突、descriptor/header/父链/容量/截断等不可证明损坏 | `LAYOUT_ERROR + UNREPAIRABLE`（不修改文件） |
| 不支持的特性或版本（如上述 `UNSUPPORTED` 行） | 既有状态 + `UNKNOWN` |
| `zeroed_grain` 选项非 0/1 或用于 flat 子格式创建 | `INVALID_ARGUMENT + UNKNOWN` |
| 公开 `MUST_CREATE \| SAFE_REPAIR` | `UNSUPPORTED + UNKNOWN`（不创建文件） |
| FLAT extent 文件不覆盖 `offset+size` | `LAYOUT_ERROR` |
| 主文件、extent、父盘缺失（含 hint 指向缺失文件、DDB UUID 扫描无候选、只有 parentCID） | `NOT_FOUND` |
| 父盘 CID / DDB UUID / 修改 UUID / 容量不匹配、候选修改 UUID 不匹配、多候选、父盘 hint 非法/越界、自引用/环、父链深度超限、父盘 hint 无 CID/UUID 可校验 | `LAYOUT_ERROR` |
| 文件打开/读写/fsync 失败 | `IO_ERROR` |
| 内存分配失败 | `NO_MEMORY` |
| `READ_ONLY` 下写、`fill_range`、`resize`、discard、compact | `UNSUPPORTED` |
| discard 范围 `offset > size_bytes` 或 `length > size_bytes - offset` | `INVALID_ARGUMENT` |
| discard 用于 `monolithicFlat` / `twoGbMaxExtentFlat` 等非 SPARSE 镜像 | `UNSUPPORTED` |
| compact 用于非 `monolithicSparse`（flat/split/stream 等）或只读镜像 | `UNSUPPORTED` |
| compact/resize 读取旧元数据发现坏 GTE、坏 descriptor 或元数据布局不一致 | `LAYOUT_ERROR`（清理临时文件，原镜像不变） |
| resize 容量为 0、非 512 对齐 | `INVALID_ARGUMENT`（`size_bytes` 与文件不变） |
| resize 差分盘（或 split 类型）尺寸变化；目标容量导致 GD/GT/元数据无法在 32 位扇区偏移内表示 | `UNSUPPORTED`（`size_bytes` 与文件不变） |
| 创建目标（主文件或任一 extent）已存在 | `ALREADY_EXISTS` |
| 子盘首次写后 descriptor/CID 写回失败 | 返回 `IO_ERROR` 并阻止后续写 |

创建约束：

- `create_size_bytes` 必须按 512 字节对齐；基础盘要求非零，子盘为 0 时继承父盘容量；不满足时返回 `INVALID_ARGUMENT`/`LAYOUT_ERROR`，且不留下新建文件
- 内部选项 `subformat` 非法、`split_size_bytes` 非 512 对齐、子盘 link type 非法返回 `INVALID_ARGUMENT`；`sector_size` 非 0/512 返回 `UNSUPPORTED`
- split extent 数量超过 `VMDK_MAX_EXTENTS`（64）返回 `LAYOUT_ERROR`
- 已有非空镜像用 `ALLOW_CREATE` 打开时不检查创建容量
- `MUST_CREATE` 目标或任一派生 extent 已存在时返回 `ALREADY_EXISTS`，不截断也不删除
- 目标文件名含控制字符、双引号或非法路径字符时返回 `INVALID_ARGUMENT`

### 3.9 discard、compact 与 resize（阶段 5）

**内部 discard（`vmdk_file_discard_range`）**：

- 支持范围：所有 extent 均为 SPARSE 的镜像（`monolithicSparse` 与 `twoGbMaxExtentSparse`，基础盘或子盘）；任何 FLAT extent（`monolithicFlat`、`twoGbMaxExtentFlat`）返回 `UNSUPPORTED`；只读打开返回 `UNSUPPORTED`；`offset`/`length` 为字节粒度，允许非 512/非 grain 对齐；`length == 0` 返回成功；越界返回 `INVALID_ARGUMENT`。
- 基础 sparse 盘：
  - 未分配 grain（GTE=0）或显式零 grain（GTE=1）的整 grain discard 保持等价零语义（不分配、不扩展文件）；基础盘整 grain discard 统一把 GTE 置 0（含 GTE=1→0），并释放逻辑分配（`allocated_grains` 递减）
  - 已分配 grain（GTE>1）整 grain discard：基础盘置 GTE=0（主 GT + 冗余 GT 同步，宿主空间留给 compact 回收）；`zeroed_grain` 基础盘同样置 0
  - 部分 grain discard：GTE=0 或 GTE=1 已是零，不分配；GTE>1 原地清零被丢弃区间，其余字节和 GTE 保持不变
- 差分子盘：
  - 整 grain discard 绝不置 GTE=0 回退父盘：未启用 `zeroed_grain` 时，未分配 grain 分配一个零初始化 grain，已分配 grain 原地清零并保留 GTE；启用 `zeroed_grain` 时置 GTE=1（主/冗余 GT 同步，释放原分配），未分配 grain 直接写 GTE=1 不扩展文件
  - 部分 grain discard：GTE=0 先按 COW 复制父盘完整 grain 再清零子区间并发布 GTE；GTE=1 已有显式零，保持不变；GTE>1 原地清零子区间，其余字节保持
  - 复用阶段 3/4 的 `vmdk_sparse_store_chunk` / GTE 校验逻辑；父盘始终只读；子盘首次修改按既有规则更新 CID
- `fill_range(value=0)` 不等价于 discard：仍走普通写零/COW 语义（基础盘未分配 grain 上的整块零 fill 在未启用 `zeroed_grain` 时会分配零 grain，启用时写 GTE=1；子盘部分零 fill 走 COW）
- discard 不改变逻辑容量、descriptor 与父链；写回的元数据需由后续 `flush` 持久化

**内部 compact（`vmdk_file_compact`）**：

- 支持范围：仅 `monolithicSparse` 基础盘/子盘；其他子格式（flat/split/stream 等）与只读打开返回 `UNSUPPORTED`。
- 实现：同目录创建排他临时文件，按当前容量与 sparse header 参数（grain size、version/flags、是否冗余 GD/GT）重建标准布局；逐 grain 扫描旧 GT：
  - 基础盘：已分配的全零 grain 释放为 GTE=0；GTE=1 保留；非零 grain 依次紧凑追加到新数据区，尾部最后一个不完整 grain 在容量外的字节清零
  - 子盘：启用 `zeroed_grain` 时全零 grain 转为 GTE=1；否则与父盘（经完整父链读取）对应逻辑 grain 内容完全相同的 grain 释放为 GTE=0；其余保留为已分配 grain；未启用 `zeroed_grain` 且父盘内容非零的零 grain 保留（不能转 GTE=0/1）
  - descriptor 原始字节（含 CID、parentCID、parentFileNameHint、DDB UUID 与填充）逐字节复制，不改写 CID、不改容量、不修改父盘
  - 先写新 header/descriptor/GD/GT/grain，`fsync` 新文件，关闭新旧句柄后用同目录原子替换（POSIX `rename` / Windows `MoveFileExW(REPLACE_EXISTING|WRITE_THROUGH)`）替换原文件并重新打开；任何失败关闭并删除本次临时文件，原镜像文件保持不动；替换失败且原文件可重新打开时上下文继续可用
- 结果 `vmdk_compact_result`：`old_size_bytes`、`new_size_bytes`、`old_allocated_grains`、`new_allocated_grains`、`released_grains`；`result` 可为 NULL。压缩后逻辑内容、逻辑容量、已分配 grain 计数、CID/父链、重新打开和 `SAFE_REPAIR`/完整校验均保持一致

**resize（公开 `img_instance_resize`）**：

- 边界校验：先检查只读（`UNSUPPORTED`）、`write_broken`（`IO_ERROR`），目标容量必须非零且 512 对齐（否则 `INVALID_ARGUMENT`）；`target == current` 对所有类型返回成功；差分盘（`parent != NULL`）任何尺寸变化返回 `UNSUPPORTED`；失败不改变 `size_bytes`、`disk->size_bytes`、逻辑容量与已有数据；成功后立即更新 `io->size_bytes`
- `monolithicSparse` 基础盘 grow/shrink：
  - 通过同目录临时文件按新容量重建标准 sparse 布局（与 compact 共用 `vmdk_monolithic_rebuild`）：按新容量重新计算 `gt_count`/`gd_sectors`/RGD/GT/GD 偏移并把 `grain_offset` 对齐到新元数据末尾后的 grain 边界（必要时从 128 等旧偏移移动到新偏移，不会把 GD/GT 放到 EOF 破坏 32 位 GTE 语义）
  - 原容量内已分配非零 grain 复制到新布局；`GTE=1` 保留；全零 grain 释放为 GTE=0；新容量之外不可见的尾部 grain 丢弃且不再保留
  - 扩容新增区间（含收缩后再次扩容、以及最后一个部分 grain 被隐藏的尾部字节）读零；旧数据保持
  - 同步更新 sparse header `capacity`、`gdOffset`/`rgdOffset`/`grainOffset`、主/冗余 GD/GT，以及嵌入 descriptor 的 extent 扇区数（保留 descriptor 其他字段、CID、DDM 与零填充，24 位十进制长度变化允许）；先写新文件并 flush，再原子替换原文件；失败清理临时文件，原容量与数据不变
  - 目标容量导致元数据偏移超出 32 位扇区表示范围等无法安全布局时返回 `UNSUPPORTED`，不改镜像
- `monolithicFlat` 基础盘 grow/shrink：
  - grow：先扩展 `<stem>-flat.vmdk`（offset 之后）并 flush，再通过同目录临时文件+原子替换更新 descriptor extent 扇区数；descriptor 更新失败时尽力截回原大小
  - shrink：先原子替换 descriptor 为较小 extent 大小，再截断 flat 文件；截断失败时恢复原 descriptor
  - 成功更新内存中的 extent/容量/逻辑大小并同步 `size_bytes`；保留 descriptor 的其他字段与 CID
- `twoGbMaxExtentSparse` / `twoGbMaxExtentFlat`：不做半支持；同尺寸成功，尺寸变化返回 `UNSUPPORTED` 且不修改任何文件
- 差分盘：只允许 `target == current` 返回成功，任何尺寸变化返回 `UNSUPPORTED`（父盘只读且父子容量必须一致）
- 外部工具限制（见第 5 节）：QEMU 无 VMDK resize/discard 回调，`qemu-img resize` 报不支持、`qemu-io discard` 可能返回成功但为 no-op；VirtualBox `modifymedium --compact` 对 VMDK 不支持，`--resize` 对 dynamic sparse 历史版本可能 no-op；因此 resize/discard/compact 以插件内测试 + `qemu-img info/map/check`、文件大小与内容比对做验证
- 与 VDI 的差异：VDI 有追加 journal 并在 `vdi_api.h` 暴露 discard/compact，VMDK 不引入非标准 journal，discard/compact 只作为 `vmdk_api.h` 内部能力，compact/resize 采用同目录临时文件重建 + flush + 原子替换；VDI 固定盘不支持 discard/compact，VMDK 的 `monolithicFlat` 同样拒绝 discard/compact 但支持 resize；VMDK 差分盘零语义依赖 GTE=1（`zeroed_grain`）或分配零 grain，不能像基础盘一样用 `GTE=0` 表示零；VMDK 的 `fill_range(0)` 与 discard 不等价

## 4. 内部模块划分

```text
mkfs/formats/vmdk/
  internal.h        VMDK 领域类型、头字段常量、descriptor/extent/disk 结构、模块接口
  vmdk_api.h        内部信息查询与 vmdk_open_with_options（含子盘父选项，不进入公开 SDK）
  host.c/.h         单个宿主文件范围读写、扩展、截断、刷盘、移除
  descriptor.c      descriptor / DDB 文本解析与生成、CID/UUID、路径解析与安全校验、CID 就地更新
  sparse.c          VMDK4 头、GD/GT/GTE 校验、布局计算、grain 读写分配与带父盘 COW
  extent.c          FLAT/SPARSE extent 对象打开、局部读写/fill/flush、释放
  create.c          四种类型的创建计划、子盘父字段写入、split 切分/命名、初始 descriptor/元数据/FLAT 文件写入
  parent.c          父链解析（hint/CID 与 DDB UUID 扫描）、唯一性/修改 UUID、路径环检测、父链打开与身份/容量校验
  repair.c          完整 GD/GT/GTE 校验、主/冗余副本一致性检查、单副本 SAFE_REPAIR、vmdk_file_check_and_repair
  discard.c         vmdk_file_discard_range：跨 extent 范围校验、sparse discard 分发、子盘 CID 更新
  compact.c         临时文件安全创建、monolithicSparse 重建核心（compact/resize 共用）、vmdk_file_compact
  resize.c          vmdk_disk_resize、monolithicFlat 扩展/截断与 descriptor 原子替换
  disk.c            入口识别、打开校验、逻辑盘跨 extent I/O 分发、父盘回退与 COW、CID 更新、信息查询、resize/fill/write 入口、关闭
  open.c            插件入口、内部 options、打开标志、创建事务、子盘父链准备与回滚清理
```

阶段 5 之后的能力边界：

- discard 仅 sparse（含 split sparse），compact 与 sparse resize 仅 `monolithicSparse`，flat resize 仅 `monolithicFlat`；不引入 VMDK journal、不修改父盘、不删除预存在文件

## 5. 测试与验证

`mkfs/tests/vmdk_tests.cpp` 覆盖：

- descriptor/header 解析与生成、BOM/CRLF/大小写/DDB 校验、多 extent 行解析、未闭合引号、QEMU 5.2 固定 10240 字节空格/NUL 填充 descriptor（末尾无换行）及中间 NUL 后非零内容负样本
- `monolithicSparse` 创建布局、64 MiB 标准布局、flags bit1 关闭样本打开
- `monolithicFlat` 创建/打开/读写/fill/flush/重开、descriptor offset、缺 extent、过短 FLAT、只读、孤立 extent 预检
- `twoGbMaxExtentSparse` 小 split 三 extent 创建、各自合法 VMDK4 头、跨 extent 边界读写/fill、重开、只读、缺 extent、容量/GD/GTE 损坏
- `twoGbMaxExtentSparse` 默认 2047 MiB 切分（2048 MiB 逻辑盘不写大块数据）和 2048 MiB 单 extent 打开/末扇区写
- QEMU 风格 `descriptorOffset=1/descriptorSize=20` 保留区的 split sparse extent 打开
- `twoGbMaxExtentFlat` 多文件创建、跨边界读写/fill、重开、只读、缺 extent、孤立 extent 清理保护
- 内部 options 校验、`MUST_CREATE | SAFE_REPAIR` 组合约束（公共 `validate_open_flags` 返回 `UNSUPPORTED + UNKNOWN`、不创建文件）、创建清理与预存在文件保护
- 独立 descriptor 路径安全（绝对/盘符/设备/`..` 越界/尾分隔符）、目录内规范化、重复元组、不支持 createType/extent 类型、损坏 header/descriptor/GD/GT/GTE/截断/空文件/COWD/未知类型等负向用例
- `MUST_CREATE` 冲突、`ALLOW_CREATE` 空文件初始化与预存在文件保护
- 阶段 3 父子差分盘：
  - QEMU 风格 `parentCID + parentFileNameHint` 子盘创建/打开/读取父盘/部分写 COW 复制其余 grain/整块非零写/整块写零/整块零 fill/部分零写/部分零 fill/跨 grain fill/已分配 grain 直接写/重开/只读拒绝写；父盘文件字节和 CID 不变
  - 子盘首次写更新 CID：嵌入式 descriptor（monolithicSparse 子盘）与独立 descriptor（split sparse 子盘，含 QEMU 10240 字节 NUL 填充）均就地更新并持久化，保留 parent 字段与填充长度
  - 父盘为 `monolithicFlat`、`twoGbMaxExtentSparse`、`twoGbMaxExtentFlat` 时的子盘读取与 COW，父盘目录文件快照不变
  - 多级链（base -> child1 -> child2）读取、部分写 COW 复制上层 grain、父盘文件不变；父盘 CID 变化后孙子盘打开因 `parentCID` 失配返回 `LAYOUT_ERROR`
  - VirtualBox 7.2 风格子盘：`parentCID=ffffffff`、无 hint、DDB `ddb.uuid.parent` 扫描同目录匹配；独立紧凑 descriptor 与嵌入式 descriptor 两种样本；父盘 `modification` 非零时 `parentmodification` 校验；同 `ddb.uuid.image` 的诱饵候选按修改 UUID 唯一选择；修改 UUID 不匹配、多候选、父 UUID 缺失分别返回 `LAYOUT_ERROR`/`NOT_FOUND`；VirtualBox 风格子盘创建（含 `create_size_bytes=0` 继承容量）与 COW/CID 更新
  - 错误边界：父盘缺失/仅 parentCID/父 CID 不匹配/父 UUID 不匹配/容量不匹配/绝对 hint/目录逃逸/自引用环/两节点环/超过 64 层链均返回对应错误；父盘位于子目录的相对 hint 可用
  - 创建子盘：QEMU 与 VirtualBox 风格、容量继承与校验、父盘缺失/容量不匹配/非 monolithicSparse 子格式/非法 link type/父盘逃出子目录树/VirtualBox 父盘跨目录/VirtualBox 父盘无 UUID/目标已存在时的错误与清理（不留下新建文件、不修改既有文件）
- 阶段 4 完整校验、SAFE_REPAIR、zeroed_grain 与能力边界：
  - 打开结果矩阵：创建、普通打开、可写 `SAFE_REPAIR`、只读 `SAFE_REPAIR` 对干净镜像返回 `OK + CLEAN`，只读 `SAFE_REPAIR` 仍拒绝写；`MUST_CREATE | SAFE_REPAIR` 返回 `UNSUPPORTED + UNKNOWN` 且不创建文件；缺失文件返回 `UNKNOWN`；可修复镜像普通打开返回 `LAYOUT_ERROR + REPAIRABLE` 且文件不变，只读 `SAFE_REPAIR` 返回 `UNSUPPORTED + REPAIRABLE` 且文件不变，可写 `SAFE_REPAIR` 返回 `OK + CLEAN` 并修复，重开返回 `CLEAN`；双 GD 损坏带 `SAFE_REPAIR` 返回 `LAYOUT_ERROR + UNREPAIRABLE` 且文件不变
  - 内部 `vmdk_file_check_and_repair` 有效检查、未知 flags 拒绝
  - 单副本修复：主 GD 损坏、冗余 GD 损坏、主 GT 内容损坏、冗余 GT 内容损坏（含内部 API 计数与重开）、64 MiB 多 GT 仅修复损坏的那张 GT 且不触碰完好 GT、split sparse 第二个 extent 的 GD 损坏；普通打开先上报 `REPAIRABLE` 且不改文件，修复后 flush 并可直接重开
  - 确定性拒绝且不改文件：两份 GD 都坏、两份 GT 都坏、两份 GT 都合法但内容不同（冲突）、descriptor 损坏、header flags/version 损坏、已分配 grain 截断、缺失 extent（`NOT_FOUND + UNKNOWN`）；普通打开或可写 `SAFE_REPAIR` 遇到不可修复损坏返回 `LAYOUT_ERROR + UNREPAIRABLE`，只读 `SAFE_REPAIR` 遇到可修复损坏返回 `UNSUPPORTED + REPAIRABLE`
  - 子盘 `SAFE_REPAIR` 只修子盘 GD、父盘字节不变且仍读父数据；父盘坏链时子盘 `SAFE_REPAIR` 失败且父子文件都不变
  - `zeroed_grain`：内部 opt-in 创建 version 2 / flags 7（monolithicSparse 与 split sparse）、默认仍 version 1 / flags 3；整块零写/fill 在未分配 grain 写 GTE=1 不分配不扩文件；已分配 GTE=1 的零写保持、非零部分写分配零基 grain 不读父盘；GTE=1 读零；非 zeroed 镜像整块零写仍分配 grain
  - 外部样本：手工构造的 version 2 / flags 7 / GTE=1 monolithicSparse 可直接打开读零并可正常分配写入；version 1 + flags bit2、version 2 无 bit2 + GTE=1 均返回 `LAYOUT_ERROR`
  - 子盘 `zeroed_grain`：GTE=0 读父盘、整块零写 GTE=1 不回退父盘且不分配、GTE=1 上非零部分写不复制父盘剩余字节、部分零 fill 走 COW 保留父盘其余字节、父盘文件不变、重开保持显式零
  - `zeroed_grain` 选项非法值/flat 子格式返回 `INVALID_ARGUMENT` 且不留下文件
  - 能力边界：设备/RDM 类 createType、`VMFSRDM`/`VMFSRAW` extent、streamOptimized version 3 + compressed/markers 标志、无压缩 version 3、header version 0、未知 extent 类型、COWD magic 等的 `UNSUPPORTED`/`LAYOUT_ERROR` 映射
  - CLI：`yumedisk-mkfs --yes` 重新打开干净 `.vmdk` 成功（普通打开不带 `SAFE_REPAIR`，返回 `CLEAN`）
- 阶段 5 discard / compact / resize：
  - discard 基础 sparse：未分配整/部分 grain 保持不分配；已分配整 grain 置 GTE=0（主/冗余 GT 同步）并递减分配计数；部分 grain 原地清零且其余字节/其他 grain 不变；跨 grain、跨 split extent 边界；`zeroed_grain` 基础盘 GTE=1 整块释放为 0、部分 discard 保持 1；`fill_range(0)` 在未分配基础 grain 上仍分配零 grain（证明与 discard 不等价）；只读与越界错误；flat / split flat 拒绝
  - discard 子盘：未分配整 grain 读零且不回退父盘（非 zeroed 分配零 grain，zeroed 写 GTE=1 不分配）；部分 grain discard 对 GTE=0 先 COW 父盘完整 grain 再清零；已分配整/部分行为；zeroed 子盘整块释放为 GTE=1、部分保持 1；`fill_range(0)` 仍走普通写零/COW；父盘字节不变、子盘 CID 更新、重开保持
  - compact 基础盘/子盘：全零已分配 grain 释放、文件缩小、数据一致、CID/descriptor/父链保持、重开、二次 compact 稳定、空镜像保持仅元数据大小、无冗余 GD/GT（flags=1）保持、无临时文件残留；子盘释放与父盘相同的 grain、非 zeroed 保留零 grain、zeroed 子盘转 GTE=1；flat/split/只读拒绝且不改文件；旧 GT 损坏导致 compact 失败时返回 `LAYOUT_ERROR`、清理临时文件、原文件不变
  - resize `monolithicSparse`：1 MiB→2 MiB→40 MiB（跨 GT）→1 GiB（`grainOffset` 从 128 重排到 384、gt_count=32）扩容、旧数据保持、新区域读零、header/嵌入 descriptor 更新、CID 保持、重开；缩容到 512 KiB 丢弃尾部、再扩回不复活旧数据；非 grain 对齐缩容（200 扇区）保留可见前缀、扩回后隐藏尾字节读零；零容量/非 512 对齐 `INVALID_ARGUMENT`；无法布局的超大容量与只读返回 `UNSUPPORTED` 且不改文件；旧 GTE 损坏时 resize 失败清理临时文件并保持容量/文件
  - resize zeroed_grain 保留 version 2/flags 7 与 GTE=1
  - resize 差分盘：同尺寸成功、扩/缩返回 `UNSUPPORTED`，子盘/父盘字节与数据不变
  - resize `monolithicFlat`：扩/缩、descriptor extent 大小更新、flat 文件大小、数据保持、新区读零、缩容隐藏尾部、重开、只读拒绝
  - resize split sparse / split flat：仅同尺寸成功，尺寸变化返回 `UNSUPPORTED` 且目录文件不变

构建与测试：

```bash
cmake -S mkfs -B build/mkfs
cmake --build build/mkfs
(cd build/mkfs && ctest --output-on-failure)
```

外部互操作（Windows 本地 QEMU 10.1.0 / VirtualBox 7.2.10；VM Debian 11 固定环境 QEMU 5.2 / VirtualBox 7.2.24 / libvmdk 20200926）：

- 本插件生成的 `monolithicFlat`、`twoGbMaxExtentSparse`（默认 2047 MiB 切分）、`twoGbMaxExtentFlat` 可被 `qemu-img info/check/map` 和 `qemu-io` 读取，`VBoxManage showmediuminfo` 识别为对应 Fixed / dynamic split2G / fixed split2G 变体
- QEMU 生成的 `monolithicFlat`、`twoGbMaxExtentFlat`、3 GiB `twoGbMaxExtentSparse`（2 GiB + 1 GiB，QEMU 风格 extent 头）与 VirtualBox 7.2.24 生成的 2100 MiB `Split2G`（2047 MiB + 剩余，VirtualBox 风格 extent 头）均可被本插件打开、跨 extent 边界写完并由 `qemu-img check` 通过
- 父子差分盘（QEMU 5.2 / VirtualBox 7.2.24）：
  - QEMU 5.2 生成的 backing child（hint + parentCID，含 10240 字节 descriptor 填充）可被本插件打开/COW，写后子 CID 变化可被 QEMU 重新识别，父盘哈希不变
  - VirtualBox 7.2.24 `createmedium --diffparent` 子盘（`parentCID=ffffffff`、无 hint、DDB UUID）可被本插件按同目录扫描打开/COW；`parentmodification` 为全零的样本验证通过
  - 本插件创建的 QEMU 风格子盘可被 `qemu-img info --backing-chain`、`qemu-img check` 与 `qemu-io` 识别和读写；本插件创建的 VirtualBox 风格子盘可被 VirtualBox 识别 DDB UUID 父盘（隔离 `VBOX_USER_HOME` 下未注册父盘时报 `Parent medium not found` 属 VirtualBox 注册表行为）
  - `vmdkinfo` 可读取本插件子盘/父链的 metadata
  - 限制：父盘 hint 使用 `../base.vmdk` 或绝对路径时本插件按安全策略拒绝 `LAYOUT_ERROR`；子盘创建仅支持 `monolithicSparse`，非 QEMU/VirtualBox 产物中的 flat 子盘虽可打开读取但无父盘回退语义
- 校验、`zeroed_grain` 与能力边界：
  - QEMU 5.2 `qemu-img create -f vmdk -o subformat=monolithicSparse,zeroed_grain=on` 生成的 version 2/flags 7 样本可被本插件打开，GTE=1 区域读零并可正常写入；`qemu-img info/check/map` 与 `qemu-io` 接受该样本
  - VirtualBox 7.2.24 不纳入 zeroed-grain 验证链；默认 version 1/flags 3 镜像可被 VirtualBox 正常识别和克隆
  - `SAFE_REPAIR` 单副本 GD/GT 修复由插件测试验证（含 flush、重开与内容比对）；`qemu-io` 无法验证修复计数
  - `streamOptimized`、COWD/`vmfsSparse`、seSparse、设备/RDM 等能力边界由插件负向测试覆盖
- discard / compact / resize：
  - discard：`monolithicSparse` 基础盘与 QEMU 风格差分子盘整 grain/部分 discard 后通过 `qemu-img check`、`qemu-img map` 和 `qemu-io` 复核，map 反映整 grain 释放与子盘不回退父盘；`qemu-io discard` 在 QEMU 中可能为 no-op，不作为语义裁判；split sparse discard 由插件测试覆盖
  - compact：`monolithicSparse` 基础盘/差分子盘 compact 后由 `qemu-img info/check/map` 和 `qemu-io read` 复核，数据一致、宿主文件缩小、子盘仍按父链读出父内容
  - resize：`monolithicSparse` 基础盘扩/缩与 `monolithicFlat` 扩/缩后由 `qemu-img info/check/map`、`qemu-io` 和 `vmdkinfo` 复核容量与新旧区域数据；QEMU 不支持 VMDK resize，不作为 resize 生产者
  - 限制：VMDK discard 是插件内部能力，公开 SDK 和 CLI 没有 discard/compact 入口；`fill_range(0)` 不等价于 discard；VMDK 没有 journal，compact/resize 通过同目录临时文件 + 原子替换保证原镜像不被破坏，未做崩溃点注入的外部验证
- descriptor 编码：
  - VM Debian（Linux `iconv`）与 Windows 本机 VMware Workstation（`vmware-vdiskmanager` build 24832109）验证白名单编码及别名的大小写不敏感匹配：UTF-8/`utf8`、GBK/`CP936`、Big5、Shift_JIS、`windows-1252`、ASCII，含中文/日文/重音 extent 文件名
  - `GB18030`、UTF-16 系列、EUC-JP 等非白名单编码被本插件拒绝；缺失或空 `encoding` 按严格 UTF-8 解码（QEMU/VirtualBox 不解析该字段；VMware 在中文环境对缺失 `encoding` 的中文名样本按系统 GBK 处理、空值报编码错误）

Windows 宿主侧在 `windows/img-host/tests/plugin_host.rs` 验证 `.vmdk` 插件加载、创建、重开、读写和只读行为。
