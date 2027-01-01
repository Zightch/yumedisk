# VMDK 格式实现调研

- 调研日期：2026-12-26
- 仓库基线：`a5ac61f3082ab66498173a505873deef7846ebfd`（2026-12-26，`文档: 更新 README 与宣传草案`）
- 目的：为 `yumedisk-img.vmdk` 插件立项提供格式、外部实现、ABI 接入、验证矩阵和风险依据；本次不修改实现代码，不提交、不推送。
- 范围：常规宿主 VMDK 基础盘、多文件 extent/descriptor、父子差分盘、flush、discard/compact、resize 可行性；COWD、streamOptimized、seSparse 作为兼容性边界单列。
- 可信度记号：
  - **A**：厂商官方规范/官方源码/官方发行包/发行版包元数据。
  - **B**：成熟开源实现或经过交叉验证的逆向文档；不能单独替代官方规范。
  - **C**：社区帖、书目索引、第三方转载；只用于线索或佐证，不作为格式语义的唯一依据。
  - **[S#]** 见文末“来源、版本与可信度”。

## 0. 结论摘要

1. **建议主线范围**：第一阶段做 `monolithicSparse` 基础盘；第二阶段做独立 descriptor + `FLAT`/`SPARSE` 多 extent（`monolithicFlat`、`twoGbMaxExtentSparse`、`twoGbMaxExtentFlat`）；第三阶段做父子差分盘的只读父链、写时复制、CID 校验和链管理。[S1][S2][S8]
2. **VMDK 的核心不是单一“块表”**：文本 descriptor 描述逻辑磁盘由哪些 extent 顺序拼接；宿主 sparse extent 才有 VMDK4 头、grain directory（GD）、grain table（GT）和 64 KiB 默认 grain。descriptor 的 `version` 与 sparse extent 头的 `version` 是两个不同概念，不能混用。[S1][S2][S3]
3. **GTE 语义必须区分基础盘和差分子盘**：`GTE=0` 在基础盘读零，在子盘表示“读父盘”；`GTE=1` 仅在 sparse header `version>=2` 且 flags bit 2 置位时表示“显式零”；`GTE>1` 指向本 extent 的 grain。因此差分盘的 discard/整块写零不能简单写成 `GTE=0`，否则会回退父盘。[S1][S8]
4. **父子链存在两种现实兼容路线**：
   - VMware/QEMU 风格：descriptor 中 `parentCID` 等于父盘 `CID`，并有 `parentFileNameHint`；QEMU 首次写入会更新 `CID`，父盘变更后子的 `parentCID` 失配会在访问父盘时报错。[S1][S8]
   - VirtualBox 7.2 风格：源码和 7.2.10 本地实测显示，差分子盘写 `parentCID=ffffffff`、不写 `parentFileNameHint`，而是用 DDB 的 `ddb.uuid.parent` 等 UUID 建立父子关系。只支持“hint + parentCID”会漏掉 VirtualBox 生成的 VMDK 差分盘，甚至把它误当基础盘。[S6][S16]
   - 建议同时支持两种解析路径，并以 CID 或 DDB UUID 唯一匹配校验，禁止静默降级为无父盘。[S6][S10][S16]
5. **COWD（`vmfsSparse`/`VMFSSPARSE`，ESX 旧式 delta）不要放进首版写路径**：它没有冗余 GD/GT、GT 为 4096 项、默认 grain 仅 1 个扇区，头部还带 `generation/freeSector` 等状态字段；VirtualBox 7.2.24 的 VMDK 解析器不接受 `VMFSSPARSE` extent，QEMU 可读 COWD，libvmdk 可读 COWD。建议只做识别与只读兼容（或更晚），不创建、不写入。[S1][S6][S8][S10]
6. **streamOptimized 不适合随机读写 ABI**：它带压缩 grain、marker 和文件尾 footer，VMware 文档明确说明“不支持随机读写”，QEMU 对已分配压缩 grain 的重写会失败。建议只读兼容或首版直接 `UNSUPPORTED`，不创建。[S3][S8][S16]
7. **外部实现能力差异必须按“验证工具”而不是“语义裁判”看待**：
   - QEMU 5.2（Debian 11）：可创建/读写常规 VMDK、可做 backing file，但不支持 resize、没有 VMDK discard 回调（`qemu-io discard` 可能返回成功但实际无操作）、`qemu-img check` 只做浅层检查且 `-r` 不支持修复、不能作为 discard/compact/resize 的语义验证器。[S8][S9][S16]
   - VirtualBox 7.2：可创建 Standard/Fixed/Split2G/Stream/差分盘，`--compact` 对 VMDK 报未实现；源码有 grow-only 的 `vmdkResize`，但手册把 `--resize` 写成仅 VDI/VHD，且本地 7.2.10 对动态 sparse 的 `--resize` 实测为无报错但容量不变，需在 7.2.24 上复测。[S5][S6][S16]
   - libvmdk：只读、alpha，`libvmdk-utils` 只有 `vmdkinfo`/`vmdkmount`，适合元数据读取和只读挂载验证，不支持写入/创建/修复。[S10][S11]
8. **建议的插件边界**：沿用 VDI 的“公开 ABI 只暴露 `img_io`，格式专项能力放插件内部 `vmdk_api.h`”模式；公开入口只创建 `monolithicSparse` 基础盘；多 extent、差分盘创建、discard、compact 走插件内部 API 和专项测试。[R1][R2]
9. **创建默认值建议**：`monolithicSparse`、`createType="monolithicSparse"`、descriptor `version=1`、grain 64 KiB（128 扇区）、`numGTEsPerGT=512`、sparse header version 1、flags `0x00000003`（newline detect + redundant GD/GT）、descriptor 放 sector 1 且占 20 sectors、`CID` 随机非 `ffffffff`、`parentCID=ffffffff`、数据首 grain 对齐；`zeroed_grain` 作为内部 opt-in（version 2 + flags `0x7`），首版默认关闭。VirtualBox 7.2.24 源码未实现 GTE=1 的零 grain 语义，本地 7.2.10 甚至直接拒绝含 GTE=1 的 QEMU `zeroed_grain` 样本，因此开启该选项会牺牲与 VirtualBox 的互操作性。[S1][S6][S8][S16]
10. **实现顺序建议**：先打通单文件基础盘和独立校验工具；再做多 extent；再接入父链与 COW；最后做 safe repair、内部 discard/compact、受限 resize。不要一开始同时做全部格式和全部管理操作。[S8][S10][S16]
11. **Debian 11 验证基线**：`qemu-utils 1:5.2+dfsg-11+deb11u3`、`libvmdk-utils 20200926-2`、`vmdk-stream-converter 0.2-7`（实际是依赖 `python3-vmdkstream` 的过渡包）；VirtualBox 7.2.24 有 Oracle 官方 bullseye `.deb`，但不在 Debian 11 官方仓库。Debian 11 的 LTS 已于 2026-08-31 结束，当前已不是受支持发行版，验证环境应固定镜像和包缓存。[S11][S12][S13]

---

## 1. 资料范围与阅读方式

本报告优先采用：

- VMware 官方规范与官方 VDDK 文档：[S1][S2][S3]，以及 VMware 官方开源项目 `open-vmdk` 仓库内附带的规范 PDF 和 streamOptimized 写入实现：[S4]。
- Oracle VirtualBox 7.2.24 用户手册和完整源码包中的 `VMDK.cpp`/`VD.cpp`：[S5][S6]。
- QEMU 5.2（Debian 11 对应版本）和 master 分支的 `block/vmdk.c`、`block/io.c`、`qemu-io-cmds.c`：[S7][S8][S9]。
- libvmdk 的 README、逆向格式文档和头文件：[S10]，以及 Debian 包元数据：[S11]。
- Debian 11 发行版和包版本信息：[S11][S12][S13]。
- 本地 Windows 环境上的 QEMU 10.1.0、VirtualBox 7.2.10r174163 交叉实测：[S16]。这些实测只用于补充观察，不等同于 Debian 11 验证结果。

**关于 VMware 5.0 规范的可获取性**：旧 URL `http://www.vmware.com/support/developer/vddk/vmdk_50_technote.pdf` 在调研日已返回 404；VMware/Broadcom 文档门户的部分 `vdc-download.vmware.com` 链接返回 401，社区也有“何处下载 5.0 规范”的讨论帖。[S14][S15] 本报告实际读取的是 VMware 官方 `open-vmdk` 仓库中的同文件 `vmdk_50_technote.pdf`。[S4] 另读取了保留的 1.1 版技术说明和 VDDK 6.0 编程指南镜像。[S2][S3] 无法从原入口直接下载这一事实列为不确定性，而不是格式结论的不确定性。

---

## 2. VMDK 格式语义

### 2.1 Descriptor 文件

VMDK link 的入口是一个 descriptor（文本或嵌入 sparse extent）。文本 descriptor 大小写不敏感，`#` 开头为注释，空行忽略；典型内容来自 5.0 规范示例：[S1]

```text
# Disk DescriptorFile
version=1
CID=fffffffe
parentCID=ffffffff
createType="twoGbMaxExtentSparse"
# Extent description
RW 4192256 SPARSE "test-s001.vmdk"
RW 4192256 SPARSE "test-s002.vmdk"
RW 2101248 SPARSE "test-s003.vmdk"
# The Disk Data Base
#DDB
ddb.adapterType = "ide"
ddb.geometry.sectors = "63"
ddb.geometry.heads = "16"
ddb.geometry.cylinders = "10402"
```

字段与语义：

| 字段 | 语义 | 关键约束/备注 |
| --- | --- | --- |
| `version` | descriptor 版本 | 常规为 1；VDDK 文档说明 VMDK 文件版本 3 可带 `changeTrackPath`（CBT 辅助文件）；首版只支持 1，其他返回 `UNSUPPORTED`。[S1][S3] |
| `CID` | 当前 link 的内容 ID，32 位十六进制 | base/child 均有；内容首次修改后应更新。`CID_NOPARENT` 是 `ffffffff`，不是合法的普通 CID 约定值。[S1] |
| `parentCID` | 父 link 的 `CID` | base 为 `ffffffff`；标准差分 link 为父盘当前 `CID`。[S1] |
| `createType` | 磁盘类型 | `monolithicSparse`、`monolithicFlat`、`twoGbMaxExtentSparse`、`twoGbMaxExtentFlat`、`streamOptimized`、`vmfsSparse`、`vmfs` 等。[S1][S3][S8] |
| `parentFileNameHint` | 父盘路径提示 | 仅 delta link；相对路径相对 descriptor 所在目录；是 hint，不应绕过 CID 校验。[S1][S8] |
| `# Extent description` | 按逻辑偏移顺序列出 extent | 每行 `Access SizeSectors Type "Filename" [Offset]`；逻辑偏移从 0 开始连续拼接。[S1][S2] |
| `#DDB` | Disk Database，键值元数据 | `ddb.adapterType`、`ddb.geometry.*`、`ddb.uuid.*` 等；非功能必需项，但跨实现互操作需要保留基本字段。[S1][S5][S6] |

Extent 行规则：

| 字段 | 取值 | 说明 |
| --- | --- | --- |
| Access | `RW` / `RDONLY` / `NOACCESS` | 首版建议只接受全部 `RW`；其他可按只读策略处理或返回 `UNSUPPORTED`。 |
| Size | 扇区数（512 字节/扇区） | 必须 >0；所有 extent 的和必须等于逻辑盘容量，不能溢出。[S1] |
| Type | `FLAT`、`SPARSE`、`ZERO`、`VMFS`、`VMFSSPARSE`、`VMFSRDM`、`VMFSRAW` | 常规宿主盘用 `FLAT`/`SPARSE`；`VMFSSPARSE` 对应 COWD；`ZERO` 为全零 extent（VirtualBox 可识别，QEMU 不识别）。[S1][S2][S6][S8] |
| Filename | 相对 descriptor 目录的路径，通常加双引号 | 空、含换行/双引号 NUL、越界路径应拒绝或严格规范化。 |
| Offset | 仅 FLAT/设备类，单位为扇区 | 常规预分配盘为 0；非零时物理偏移 = `offset*512`。[S1][S8] |

**命名不一致**：5.0 规范正文把 split 类型写成 `2GbMaxExtentSparse`/`2GbMaxExtentFlat`，但同页示例、1.1 规范、QEMU、VirtualBox 以及实际 descriptor 都使用 `twoGbMaxExtentSparse`/`twoGbMaxExtentFlat`。实现和创建应使用 `twoGbMaxExtent*`，打开时可以把前者仅作为已知别名谨慎兼容；不要反过来生成 `2Gb...`。[S1][S2][S8][S16]

**descriptor 编码**：libvmdk 文档认为默认 UTF-8，但也观察到 `GBK`、`Big5`、`Shift_JIS`、`windows-1252` 和 `encoding=` 字段；VMware/VDDK 推荐 ASCII 路径。首版建议明确只接受 ASCII/UTF-8（含 BOM 可选），遇到未知 `encoding` 返回 `UNSUPPORTED`，不要静默按 UTF-8 解码后猜测路径。[S3][S10]

### 2.2 磁盘类型与文件布局

| createType | 典型文件 | 数据组织 | 本插件建议 |
| --- | --- | --- | --- |
| `monolithicSparse` | 单个 `<name>.vmdk` | 文件内嵌 descriptor（通常 sector 1 起 20 sectors）+ VMDK4 sparse 元数据 + grains | **P0 必做，默认创建类型**。[S1][S8][S16] |
| `monolithicFlat` | `<name>.vmdk` + `<name>-flat.vmdk` | 独立 descriptor + 单个 FLAT extent | **P1 必做**；可实现固定容量/读写，不预分配物理零。[S1][S8][S16] |
| `twoGbMaxExtentSparse` | descriptor + `<name>-s001.vmdk`、`-s002...` | 每个 extent 为独立 VMDK4 sparse 文件；每 extent 逻辑大小通常 ≤ 2 GiB | **P1 必做**；创建用 2047 MiB，读取兼容到 2 GiB。[S1][S6][S8] |
| `twoGbMaxExtentFlat` | descriptor + `<name>-f001.vmdk`、`-f002...` | 多个 FLAT 文件 | **P1 必做**；注意空间占用和创建清理。[S1][S8][S16] |
| `streamOptimized` | 单个 `.vmdk` | 压缩 grain + marker + footer；flags bit16/17、deflate | **只读可选/首版拒绝写入**；不参与创建。[S1][S3][S8] |
| `vmfsSparse`（COWD） | descriptor + `<name>-delta.vmdk` | ESX COWD v1，无冗余 GD/GT，GT 4096 项 | **P3 之后只读兼容或 `UNSUPPORTED`，不创建**。[S1][S6][S8][S10] |
| `vmfs` / `vmfsPreallocated` / `vmfsEagerZeroedThick` | descriptor + `VMFS`/`FLAT` extent | 可视为 FLAT 变体 | 可把 `VMFS` extent 按 FLAT 读；不创建 ESX 专属类型。 |
| `seSparse` / `vmfsSeSparse` | 独立二进制头 | vSphere 空间优化格式，非公开完整规范 | **拒绝**；QEMU master 也仅只读，且 journal 脏时拒绝。[S8] |
| `fullDevice` / `partitionedDevice` / `vmfsRaw` / RDM 类 | 物理设备/裸设备 | 直接把宿主设备暴露给 guest | **安全原因拒绝** `UNSUPPORTED`，不跟随 descriptor 访问任意块设备。 |

**“2 GB” 的精确值**：VMDK 5.0 规范示例的 split extent 大小是 `4192256` sectors = 2047 MiB；VirtualBox 7.2.24 源码常量也是 `2047 * 1024 * 1024`。QEMU 5.2/master 使用 `0x80000000`（2048 MiB）作为逻辑 extent 大小。创建时取 **2047 MiB** 可让文件本身加上元数据后仍尽量不超过旧式 2 GB 文件限制；打开时不要因为 QEMU 生成的 2048 MiB extent 而拒绝。[S1][S6][S8][S16]

### 2.3 Hosted Sparse Extent（VMDK4）头与元数据

SparseExtentHeader 固定占 512 字节，字段相对文件偏移如下（小端）：[S1]

| 偏移 | 大小 | 字段 | 说明 |
| --- | ---: | --- | --- |
| 0 | 4 | `magicNumber` | `0x564d444b`；小端文件字节为 `K D M V`。 |
| 4 | 4 | `version` | sparse 头版本；规范 5.0 常规为 1 或 2；QEMU 另生成 version 3（streamOptimized）并只读支持 version 3 非压缩镜像。 |
| 8 | 4 | `flags` | bit0 newline detect；bit1 冗余 GD/GT；bit2 zeroed-grain；bit16 compressed；bit17 markers。 |
| 12 | 8 | `capacity` | 本 extent 的虚拟容量（扇区）；默认须与 descriptor extent 大小一致。 |
| 20 | 8 | `grainSize` | 每个 grain 的扇区数；必须是 2 的幂且 >8（>4 KiB）；VMware/VirtualBox/QEMU 默认 128（64 KiB）。 |
| 28 | 8 | `descriptorOffset` | 内嵌 descriptor 扇区偏移；无内嵌为 0。 |
| 36 | 8 | `descriptorSize` | 内嵌 descriptor 大小（扇区）；QEMU 固定按 20 sectors 处理内嵌 descriptor。 |
| 44 | 4 | `numGTEsPerGT` | 每张 grain table 的项数；常规为 512，每张 GT 2 KiB = 4 sectors。 |
| 48 | 8 | `rgdOffset` | 冗余 grain directory 的扇区偏移；flags bit1 置位时有效。 |
| 56 | 8 | `gdOffset` | 主 grain directory 的扇区偏移；streamOptimized 头中可为 `GD_AT_END=0xffffffffffffffff`。 |
| 64 | 8 | `overHead` / grain 起始 | 规范文字称 metadata 占用扇区数；QEMU 源码把该字段当 `grain_offset`（首 grain 起始扇区）使用，VirtualBox 也写对齐后的首数据 grain 偏移（64 MiB 样本为 128）。实现应按“首 grain 偏移”校验，同时兼容这两类文档表述。 |
| 72 | 1 | `uncleanShutdown` | 非正常关闭标志；规范建议打开后检查、关闭时清零。 |
| 73 | 4 | 换行检测字符 | 常规 `0x0a 0x20 0x0d 0x0a`（`\n`、空格、`\r`、`\n`）。 |
| 77 | 2 | `compressAlgorithm` | 0 none，1 deflate（RFC 1951）；仅 flags bit16 置位时有意义。 |
| 79 | 433 | padding | 头部其余字节。 |

**版本号的三重含义**（容易混淆，必须分开处理）：

- descriptor 的 `version`：常见 1；VDDK 文档中的“VMDK 文件版本 3”指 descriptor 版本与 CBT 辅助文件 `changeTrackPath`。[S3]
- sparse 头的 `version`：5.0 规范定义 1（普通 hosted sparse）和 2（zeroed-grain GTE）；QEMU 对 `streamOptimized` 使用 3（压缩），并对非压缩 version 3 强制只读（CBT 兼容）。[S1][S8]
- QEMU `vmdk_open_vmdk4` 只拒绝 `header.version > 3`；version 3 非压缩在读写打开时返回错误“VMDK version 3 must be read only”。[S8]

**元数据布局公式**（以默认 grain 64 KiB、GT 512 项为例）：

- `grain_sectors = 128`、`grain_bytes = 65536`。
- 每张 GT 覆盖 `512 * 128 = 65536` sectors = 32 MiB。
- `grain_count = ceil(capacity_sectors / grain_sectors)`。
- `gt_count = ceil(grain_count / 512)`。
- 单张 GT 占 `ceil(512*4/512)=4` sectors；GD 占 `ceil(gt_count*4/512)` sectors（至少 1 sector）。
- 典型 `monolithicSparse` 物理顺序：sector 0 头；sector 1 起 descriptor（20 sectors）；sector 21 起冗余 GD；随后冗余 GT；随后主 GD；随后主 GT；补齐到 `grain_sectors` 边界后开始首个数据 grain。[S1][S8][S16]

对 64 MiB 磁盘（capacity=131072 sectors，2 张 GT）VirtualBox 7.2.10 实测头：`rgdOffset=21`、`gdOffset=30`、`overHead=128`，文件初始大小 64 KiB，与上述公式一致。[S16]

**GTE 编码与语义**：

| GTE 值 | 含义 | 基础盘读 | 差分子盘读 | 写行为 |
| --- | --- | --- | --- | --- |
| 0 | 未分配/不在此 extent | 读零 | 递归读父盘 | 分配新 grain；子盘需按 COW 复制父盘或低层零 |
| 1 | 显式零 grain（仅 sparse header version>=2 且 flags bit2） | 读零 | 读零，**不回退父盘** | 分配零初始化 grain 后写入；整块写零可保持 1 |
| >1 | 指向本 extent 的 grain 起始扇区 | 读 grain 数据 | 读子盘 grain 数据 | 原地修改或整块释放/转零 |

VMware 5.0 文档明确说明：`GTE==1` 时“即使有 parent link，也返回零”；这正是差分盘 discard 到零的基础。QEMU 只有在 `has_zero_grain`（flags bit2）为真时才把 1 解释为零 grain；否则会把 1 当普通扇区偏移，通常会落入头部/元数据范围，打开校验应直接拒绝。[S1][S8]

**冗余 GD/GT**：规范要求保留两份 grain directory 和 grain table；QEMU 创建时同时写主/冗余目录，VirtualBox 也默认 flags bit1。冗余副本可作为安全修复来源，但 VMDK 没有 generation/checksum，若两份都“结构合法”但内容不同，不能安全判断哪份是最新，应拒绝修复并返回 `LAYOUT_ERROR`。[S1][S6][S8]

**streamOptimized 的 footer/marker**：压缩流由 header、内嵌 descriptor、压缩 grain marker、GT marker、GD marker、footer marker、footer 和 EOS marker 组成；header 的 `gdOffset=GD_AT_END`，实际 GD 在文件尾 footer 中。解析时须以 footer 覆盖 header，并校验 marker 的 `size/type/val`。首版不做其写入路径。[S1][S3][S8]

### 2.4 COWD / `vmfsSparse`

COWD v1 头固定 2048 字节（4 sectors）：[S1]

- 偏移 0：magic `COWD`（存储值 `0x44574f43`，小端文件字节 `C O W D`）。
- 版本 1，flags 常规为 3；`numSectors`、`grainSize`、`gdOffset`（通常 4）、`numGDEntries`、`freeSector`。
- child 分支含 `parentFileName[1024]`、`parentGeneration`；通用字段含 `generation`、`name[60]`、`description[512]`、`savedGeneration`、`uncleanShutdown`。
- 无冗余 GD/GT；GT 固定 4096 项（16 KiB）；grain 默认 1 sector（512 B），范围 1 sector 到 1 MiB；单 extent 的 `numSectors` 是 32 位，容量上限约 2 TiB - 512 B。[S1][S10]

实现注意：

- COWD 的 `parentFileName` 与 descriptor 的 `parentFileNameHint` 可能同时存在，但 libvmdk 指出部分新 delta 的 COWD header 不写父文件名；不能假设任一字段必填。[S10]
- QEMU 把 `VMDK3_MAGIC`/COWD 当旧式 `vmfsSparse` extent 读取，`VMFSSPARSE` extent 与 `SPARSE` 都走 `vmdk_open_sparse`；创建路径不生成 COWD。[S8]
- VirtualBox 7.2.24 `VMDK.cpp` 的 extent 类型解析只接受 `SPARSE`、`FLAT`、`ZERO`、`VMFS`，不接受 `VMFSSPARSE`；因此把 COWD 作为常规兼容目标会与 VirtualBox 验证链冲突。[S6]
- 结论：只读识别可做，写 COWD 的收益远低于复杂度；不要在本项目首版投入 COWD 写/创建。

### 2.5 父子链、CID 与 COW

**标准语义**：[S1][S3]

- 每个 link 有 `CID`；有父时 `parentCID=父.CID`，无父时 `parentCID=ffffffff`。
- 创建子盘时记录父盘当时的 `CID`；父盘被修改后 `CID` 变化，子的 `parentCID` 失效，子盘必须失效或拒绝继续读父。
- `parentFileNameHint` 是路径提示；真正的内容身份校验是 `parentCID`（以及部分实现的 DDB `ddb.uuid.parent`）。
- 读取子盘逻辑偏移：
  1. 查子 extent 对应 GTE；
  2. `GTE=0`：递归读父盘对应逻辑偏移（父盘无数据则为零）；
  3. `GTE=1`（zeroed-grain）：直接读零，**不要**回退父盘；
  4. `GTE>1`：读子 grain。
- 写入子盘：
  - 整块覆盖可直接分配并写入，不必复制父盘；
  - 部分写必须分配新 grain，复制父盘对应完整逻辑 grain（父盘无数据补零），再写入修改区间，最后发布 GTE；
  - 整块写零：若支持 zeroed-grain，可把 GTE 置为 1；否则分配零初始化 grain（不能置 0，否则又读回父盘）。
- 父盘必须只读打开；子盘的写、discard、compact、repair 不得修改父盘文件。多级链逐级只读，循环链必须拒绝。[S1][S6][S8]

**QEMU 的实际 CID 行为**：[S8]

- 创建 backing file 时 `vmdk_read_cid(parent)` 写入子的 `parentCID`，并写 `parentFileNameHint`。
- 打开时 `vmdk_parent_open` 只读取 hint 作为 backing file；`vmdk_is_cid_valid` 在真正访问父盘时才比较 `parentCID` 与父盘当前 `CID`。不匹配时读/写返回 `-EINVAL`，不是在 open 时立即拒绝。
- 第一次实际写入后 `vmdk_write_cid(bs, random)` 更新当前 link 的 `CID`。
- 本地实测：QEMU 10.1 创建的 `child2.vmdk` 在写父盘 `base2.vmdk` 后读取未分配区域报 `Invalid argument`，与源码一致。[S16]
- 建议本插件在 open 阶段就严格校验 CID（比 QEMU 更早失败），错误映射为 `LAYOUT_ERROR`；这样 external tool 的写入后失效行为在插件中表现为确定性的打开失败。

**VirtualBox 的实际差分行为（重要偏差）**：[S6][S16]

- VirtualBox 7.2.24 `VMDK.cpp` 只在创建 descriptor 时固定写 `parentCID=ffffffff`，不写 `parentFileNameHint`；`vmdkSetParentUuid` 等 DDB UUID 才是父子关系的实际来源。
- 本地 7.2.10 实测：
  - `VBoxManage createmedium --diffparent base.vmdk` 生成的 `child.vmdk` 中 `parentCID=ffffffff`，无 `parentFileNameHint`，只有 `ddb.uuid.parent=base 的 ddb.uuid.image`。
  - `VBoxManage showmediuminfo` 能识别为 differencing，但 QEMU 只按 `parentFileNameHint` 打开 backing file，无法仅凭 VirtualBox 的 descriptor 识别父链。[S8][S16]
- 因此插件的父链识别不能只判断 `parentCID != ffffffff`。建议判定为子盘的条件：任一满足：
  1. `parentCID != ffffffff`；
  2. `parentFileNameHint` 非空；
  3. DDB `ddb.uuid.parent` 非全零；
  4. 存在非空 `changeTrackPath` 等差分/辅助字段（辅助字段首版直接 `UNSUPPORTED`）。
- 解析顺序建议：
  1. 若有 `parentFileNameHint`：按相对路径/路径策略解析候选父盘，校验其 `CID` 与 `parentCID`（若 `parentCID=ffffffff` 但存在 DDB UUID，则改走 UUID 校验）；
  2. 若有 DDB `ddb.uuid.parent`：在子盘同目录直接文件中做只读扫描，要求唯一候选的 `ddb.uuid.image` 匹配（`parentmodification` 非零时同时校验 `ddb.uuid.modification`），匹配规则可参考现有 VDI `DIFF` 实现；
  3. 只有 hint 但找不到、或只有 CID 但找不到：`NOT_FOUND`；有候选但 CID/UUID 不匹配：`LAYOUT_ERROR`；多个候选匹配：`LAYOUT_ERROR`；
  4. 逐级递归，限制深度（建议 64）并按规范化路径/文件身份/内容 ID 检测环；
  5. 父链逻辑容量必须与子盘一致（允许父盘子格式/分段方式与子不同，但逻辑大小必须相等）。
- 对安全敏感的路径策略：descriptor 可能来自不可信文件，建议默认只允许相对路径且最终规范化路径落在子盘所在目录树下；拒绝绝对路径、设备路径和逃逸出目录的 `..`。若将来需要支持 `../base.vmdk` 或绝对路径，用插件内部显式选项/上层授权，不放进公开 `img_open_request`。这是有意的安全收紧，会拒绝部分外部合法镜像，应记入文档和测试。[R1][R2]

---

## 3. 外部实现对照

### 3.1 VMware 官方文档、VDDK 与 open-vmdk

| 项目 | 结论 | 依据/可信度 |
| --- | --- | --- |
| 支持的常规类型 | `monolithicSparse`、`monolithicFlat`、`twoGbMaxExtentSparse`、`twoGbMaxExtentFlat`、`streamOptimized`、VMFS 系列；5.0 增加 `vmfsSparse`/`vmfsThin`/`seSparse` 等概念 | A；[S1][S3] |
| grain/元数据 | 默认 grain 128 sectors=64 KiB；GT 512 项；两份 GD/GT；GTE 0/1/>1 语义如上 | A；[S1] |
| 版本 2 hosted sparse | zeroed-grain GTE；version=2 且 flags bit2；用于 shrink/compact 子盘后可减少空间 | A；[S1] |
| 差分盘 | 由 descriptor 的 `parentCID`/`parentFileNameHint` 与 COWD parent 字段表达；VDDK 可打开整条链，也可用 `VIXDISKLIB_FLAG_OPEN_SINGLE_LINK` 只开当前 link | A；[S1][S3] |
| streamOptimized | OVF/OVA 流式格式，压缩 grain + marker + footer；**不支持随机读写** | A；[S3] |
| grow/shrink | `VixDiskLib_Grow` 仅 hosted disk（非 managed）；`VixDiskLib_Shrink` 回收零块、不改变容量，需先把空闲块写成零 | A；[S3] |
| 大容量 | VMDK >2 TB 需 vSphere 5.5+；VMDK 文件版本 3 与 CBT 相关；VDDK 文档提醒程序应能处理到版本 3 | A；[S3] |
| 规范定位 | 5.0 规范是格式基线，但某些细节（尤其新式 delta/parent 交互）在实现间有差异，需要源码交叉验证 | A/B；[S1][S6][S8] |
| open-vmdk | VMware 官方开源 OSS 工具，仅覆盖 raw/flat/sparse 到 `streamOptimized` 转换；`vmdk/sparse.c` 中含 descriptor 模板、zlib 压缩、footer/marker 实现，不是通用读写实现 | A；[S4] |

### 3.2 Oracle VirtualBox 7.2.24（源码与手册）

源码依据来自官方 7.2.24 tarball 的 `src/VBox/Storage/VMDK.cpp`/`VD.cpp`；本地行为用 7.2.10 实测补充：[S5][S6][S16]

| 能力 | VirtualBox 7.2.24 结论 | 备注 |
| --- | --- | --- |
| 创建类型 | `monolithicSparse`、`monolithicFlat`、`twoGbMaxExtentSparse`、`twoGbMaxExtentFlat`、`streamOptimized`、`vmfs`、raw disk 类型 | `VBoxManage createmedium --format VMDK --variant Standard/Fixed/Split2G/Stream/ESX`。[S5][S6] |
| 多 extent 上限 | 2047 MiB 切分；descriptor 可带多 extent；`SPLIT_2G` 标志 | 与 VMDK 5.0 示例一致；QEMU 为 2048 MiB。[S1][S6][S8] |
| 默认 sparse | header version 1、flags 3、grain 64 KiB、GT 512、descriptor 嵌 sector 1、RGD/主 GD 布局如第 2.3 节 | 7.2.10 实测头 bytes 与源码一致。[S6][S16] |
| COWD/`vmfsSparse` | 解析器只识别 `SPARSE/FLAT/ZERO/VMFS`，不识别 `VMFSSPARSE`；不创建 COWD | 不能拿 VirtualBox 验证 COWD 差分盘。[S6] |
| zeroed-grain（GTE=1） | 7.2.24 源码读路径未对 GTE=1 做特殊处理（非零即按扇区偏移），本地 7.2.10 对含 GTE=1 的 QEMU `zeroed_grain` 样本判为 invalid 并拒绝打开 | 不能把 VirtualBox 纳入 `zeroed_grain` 验证链；默认创建应关闭该特性。[S6][S16] |
| 差分盘定位 | DDB UUID（`ddb.uuid.image/parent/modification/parentmodification`）+ VD 层父子关系；`parentCID` 固定写 `ffffffff`，不写 `parentFileNameHint` | 与 VMware/QEMU 的 CID/hint 路线不同；7.2.10 实测确认。[S6][S16] |
| discard | `g_VmdkBackend.pfnDiscard = NULL`；无 discard 实现 | 不能用 VBox 验证 discard。[S6] |
| compact | `g_VmdkBackend.pfnCompact = NULL`；`VDCompact` 对文件后端返回 `VERR_NOT_SUPPORTED`；手册说明 `--compact` 仅 VDI | 本地 `VBoxManage modifymedium --compact` 对 VMDK 报 `VBOX_E_NOT_SUPPORTED: Compact medium operation for this format is not implemented yet!`。[S5][S6][S16] |
| resize | 源码 `vmdkResize`：只允许增大，不允许缩小；支持 fixed/split/flat/sparse 分支，sparse 分支需搬迁/重建元数据 | 手册却写 `VBoxManage modifymedium --resize` 仅 VDI/VHD；本地 7.2.10 对 64→128 MB dynamic sparse 返回 0 但容量仍为 64 MB，对 monolithicFlat 16→32 MB 成功。需在 7.2.24 上复测，不能把 VBox 当唯一 resize 验收器。[S5][S6][S16] |
| flush | `vmdkFlush` → `vmdkFlushImage`；关闭时也会 flush | 验证外部消费者落盘可见性。 |
| 路径/名称 | 支持 `RDONLY/NOACCESS` 访问模式，但写路径以 RW 为主；ZERO extent 无文件 | 首版可不支持只读 extent。 |
| 验证用途 | 适合作为“严格消费者/生产者”验证 descriptor、VBox UUID 差分链、Fixed/Split2G/Stream 兼容性 | 不适合作为 discard/compact/resize 的语义裁判。[S5][S6][S16] |

手册口径：VirtualBox 文档宣称“fully supports VMDK”，变体列出 Standard/Fixed/Split2G/Stream/ESX，同时明确指出 `--compact` 仅 VDI；`--resize` 的文字限制比源码乐观/保守不一致，必须实际命令为准。[S5]

### 3.3 QEMU `block/vmdk.c`（5.2 与 master）

源码依据：tag `v5.2.0`（commit `553032db...`，2020-12-08）与 master commit `90f51020...`（2026-12-26）。[S8]

| 能力 | QEMU 5.2（Debian 11 基线） | QEMU master（2026-12-26） |
| --- | --- | --- |
| 创建 subformat | `monolithicSparse`（默认）、`monolithicFlat`、`twoGbMaxExtentSparse`、`twoGbMaxExtentFlat`、`streamOptimized` | 同左；选项帮助仍是这五个。[S8] |
| 默认参数 | sparse header version 1（zeroed_grain 时 2，stream 时 3）；flags `RGD|NL_DETECT`（+ZERO/COMPRESS/MARKER）；grain 128 sectors；GT 512；`CID` 随机、`parentCID=ffffffff`；descriptor version=1；hwversion 4、adapter ide、toolsVersion 2147483647 | 基本一致；增加部分健壮性/限流；seSparse 在 5.2 已存在且只读，master 仍只读。 |
| 多 extent 切分 | 逻辑 `0x80000000`（2 GiB）每个；文件名 `-s###`/`-f###`；monolithicFlat 生成 `<stem>-flat.vmdk` | 同左。 |
| 打开类型 | 接受 createType：`monolithicFlat`、`vmfs`、`vmfsSparse`、`seSparse`、`twoGbMaxExtentSparse`、`twoGbMaxExtentFlat`；extent 解析 `FLAT/VMFS/SPARSE/VMFSSPARSE/SESPARSE`；不接受 `ZERO` | 同左；seSparse 仍只读，且 dirty journal 返回 `ENOTSUP`。 |
| COWD | 能读 `VMDK3_MAGIC`/`VMFSSPARSE`；创建不支持 | 同左。 |
| 差分盘创建 | 支持 `-b backing.vmdk -F vmdk`；读取父 `CID` 写 `parentCID`，写 `parentFileNameHint`；flat 禁止 backing | 同左。 |
| CID 更新/校验 | 首次实际写更新当前 CID；`parentCID` 失配在访问父盘时通过 `vmdk_is_cid_valid` 报错，不在 open 时立刻失败 | 同左。 |
| 写零/zeroed grain | `bdrv_co_pwrite_zeroes` 可用；仅当 zeroed_grain 且整 grain 对齐时可写 GTE=1；否则返回 `ENOTSUP`（QEMU 不自动分配零 grain 来满足零写） | 同左，stream 压缩写路径也更完善。 |
| discard | 驱动无 `bdrv_co_pdiscard`；通用块层在驱动无回调时直接返回成功（约等于 no-op），`qemu-io discard` 不能证明实际丢弃 | 同左；本地 10.1 实测 `discard` 后数据仍为原值、map 仍分配。[S9][S16] |
| resize | 驱动无 resize 回调；`qemu-img resize` 报 “Image format driver does not support resize” | 同左。 |
| check | 实现 `vmdk_co_check`，但 `fix` 直接 `ENOTSUP`；只遍历 cluster 检查 offset 是否越过 extent EOF；`qemu-img check -r all` 退出码 63 | 同左；不能当完整结构校验或修复器。[S8][S16] |
| compact | 无专用 compact；只能 `qemu-img convert` 到新镜像重建 | 同左。 |
| streamOptimized | 可创建/顺序写；覆盖已分配压缩 cluster 报错；压缩写需配合 `-c` 等外部调用 | 支持读取 compressed marker/footer；写入行为仍非随机可重写。 |
| 版本 3 | 非压缩 version 3 只读；压缩（stream）可写新建 | 同左。 |
| 限制 | GTE 偏移是 32 位扇区地址；grainSize >0x200000（1 GiB）或 l1_size >32M 拒绝；VMDK_EXTENT_MAX_SECTORS=2^32（2 TiB 地址空间） | 同左；本地 qemu 10.1 创建 3 GiB split 成功，2G+1G extents。[S8][S16] |
| 验证用途 | 适合作为生产者/消费者、backing chain、qemu-img check 浅层一致性、qemu-nbd 读路径；不能用 discard/resize/repair 成功与否推断格式能力 | 同左。 |

补充：QEMU `qemu-img check` 文档说明 vmdk 支持 consistency check，但代码明确 `-r` 不支持修复；退出码 63 表示“不支持检查/修复”分支，而不是镜像损坏。[S7][S8][S16]

### 3.4 libvmdk / libvmdk-utils

- 定位：libyal 的只读 VMDK 访问库，README 标注 `Status: alpha`，LGPL-3.0-or-later；API 仅提供 `read_buffer`/`read_buffer_at_offset` 等读接口，没有写入、创建、resize、修复 API。[S10]
- 支持读取：RAW/FLAT、COWD v1、VMDK sparse version 1/2/3、压缩 grain、data markers、delta links（通过 `libvmdk_handle_set_parent_handle` 手工挂父 handle）。不支持物理设备、CBT/change tracking file。[S10]
- 文档：`VMWare Virtual Disk Format (VMDK).asciidoc` 版本 0.0.15（2022-10）基于 VMware 规范 + 逆向；含大量黄色高亮“TODO/未知”，例如 descriptor 编码支持范围、部分 delta parent 字段、CBT 等。因此是 **B 级资料**，适合发现边缘格式，不应覆盖官方规范。[S10]
- Debian 11 `libvmdk-utils 20200926-2` 只安装 `vmdkinfo`、`vmdkmount`：`vmdkinfo` 读取类型、容量、CID、parent CID、parent filename；`vmdkmount` 通过 FUSE 只读挂载，并按 parent filename 尝试打开父链（源码显示不会严格校验子 `parentCID` 与父 `CID` 相等）。[S10][S11]
- VirtualBox 风格的“无 hint、parentCID=ffffffff、仅 DDB UUID”差分盘会被 `vmdkmount` 报缺 parent filename 或无法解析父链；这再次说明需要按两种父链风格分别验证。[S10][S16]

### 3.5 社区与其他工具

- `open-vmdk` 的 `vmdk-convert` 是 VMware 官方 streamOptimized 写入实现，支持 raw/flat/sparse 输入，带 zlib 压缩和 marker/footer；只适合验证 streamOptimized 产出，不应拿来当常规盘读写实现。[S4]
- Debian 11 的 `vmdk-stream-converter 0.2-7` 实际是过渡包，依赖 `python3-vmdkstream`；源码是 2011 年左右 Red Hat 的 `VMDKstream.py`，只做 raw → streamOptimized，硬编码 CID、面向 ESXi 4.1/vSphere upload；没有稳定 CLI 安装（需 `python3 -c 'import VMDKstream; ...'` 或直接运行脚本）。只作为可选生产者，不作为验证器。[S11][S16]
- Broadcom 社区帖只用于确认官方 5.0 规范链接长期存在获取困难，不作为格式语义依据。[S15]

---

## 4. 对照 `yumedisk-img` ABI 与 VDI 插件模块拆分

### 4.1 公开 ABI 约束（对照仓库现文）

依据 `docs/public/img-sdk.md` 与 `mkfs/include/img/*.h`：[R1]

- 插件只暴露一个连续逻辑盘 `img_io`：`read_at`、`write_at`、`fill_range`、`resize`、`flush`、`close`；不包含格式枚举、discard、compact、UUID、check/repair 或父盘路径参数。
- 公开 `open` 参数只有 `path`、`open_flags`、`sector_size`、`create_size_bytes`、保留字段。`MUST_CREATE` 必须排他创建；`ALLOW_CREATE` 不存在则创建；`READ_ONLY` 下写/填充/resize 返回 `UNSUPPORTED`；`SAFE_REPAIR` 允许已定义的安全修复。
- `flush` 是持久化屏障：成功前必须把此前全部可写底层文件提交到持久介质；`close` 不代替 `flush`。
- `resize` 成功后立即更新 `size_bytes`；扩容新区间默认读零；缩容丢弃新区间外数据；失败不能改变逻辑容量和已有数据。
- 插件自己负责父盘、分段文件、元数据和文件句柄；不跨 C ABI 传 `FILE*`/C++ 对象。
- 加载器只按扩展名和 `--format` 选择插件，不探测内容；`yumedisk-img.vmdk` 声明 `.vmdk`，AUTO 匹配最后一个扩展名。错误的真实格式内容由插件 `open` 返回 `LAYOUT_ERROR`/`UNSUPPORTED`。[R1]

### 4.2 可参考的 VDI 模块经验（仅参考，不作为实现结构）

> VMDK 插件内部结构按 VMDK 自身的 descriptor/extent/sparse grain 模型设计，**不要求与 VDI 文件一一对应**。下表仅用于借鉴 VDI 的边界处理经验，不作为目录/文件拆分路线；实际实现以 VMDK 领域对象（descriptor、extent、sparse grain、parent link）组织。

现有 VDI 拆分（`mkfs/formats/vdi/`）仅作对照参考：[R2]

| VDI 文件 | 职责 | 可借鉴的 VMDK 职责（非一一对应） |
| --- | --- | --- |
| `vdi_api.h` | 插件内部扩展 API（options/info/UUID/repair/discard/compact） | `vmdk_api.h`：内部 options、info、check/repair、discard、compact；不进入公开 SDK |
| `internal.h` | 上下文、块表、父子链结构、内部函数声明 | VMDK 自有上下文、extent 列表、sparse 元数据、parent link 和内部声明 |
| `header.c` | VDI 头编解码、UUID、block map 读写、sync | VMDK4 sparse 头/GD/GT 访问，descriptor 与 DDB 读写，按 VMDK 结构拆分 |
| `layout.c` | 布局计算、创建前准备、初始布局写入 | descriptor/extent 创建布局、split 命名、初始文件写入、创建回滚 |
| `host.c/.h` | 单宿主文件范围读写/truncate/flush/close | 多宿主文件对象（descriptor/各 extent/父盘），复用 `formats/common/file_ops.c` |
| `open.c` | 打开策略、创建事务、插件入口 | VMDK 入口识别、创建/打开事务、插件入口 |
| `parent.c` | 同目录扫描父盘、UUID 匹配、环检测 | 父链解析：hint/CID 与 DDB UUID 路径、唯一性、深度/环、只读父盘 |
| `io.c` | 逻辑读写/fill/resize/flush/close、block 级映射和 COW | 逻辑扇区到 extent 的映射、跨 extent 拼接、sparse grain 读写与 COW、flush/close |
| `repair.c` | 安全修复、事务计划、discard 的 plan/apply | 完整校验、冗余 GD/GT 一致性检查、可证明的单副本修复、结果对象；不复制 VDI journal |
| `compact.c` | VDI 事务式 compact | 基于 VMDK sparse 语义的 discard/空间回收 |
| `resize.c` | 动态/固定 VDI resize | 按 VMDK 布局能力实现受限 resize |
| `journal/` | VDI 追加 journal + 前滚恢复 | **不引入非标准 journal**；按 VMDK 元数据更新顺序与冗余副本处理一致性 |

VMDK 实际实现建议按领域拆分为：descriptor 解析/序列化、extent 抽象（flat/sparse/zero）、sparse extent 的 grain table/GD 管理、逻辑盘跨 extent I/O 调度、parent link/COW、创建事务和校验修复；模块名与文件边界由 VMDK 结构决定，不照搬 VDI 文件数量。

### 4.3 建议的上下文与关键内部对象（概念设计，不涉及实现代码）

- `vmdk_context`：主路径、descriptor 路径、只读/可写、日志状态、`create_type`、descriptor 版本/CID/parentCID、DDB 字段、`extents[]`（逻辑起始扇区、扇区数、类型、路径、host、只读标志）、`parent` 指针、链深度、`size_bytes`。
- 每个 sparse extent：VMDK4 头字段、grain_sectors、flags/version、GD/GT 起点、`gt_count`/`gde_sectors`/`gt_sectors`、GD 数组、GT LRU 缓存（不要把超大镜像的所有 GT 常驻内存）、`next_grain_sector` 或空闲查找策略。
- 每个 FLAT extent：host 句柄、`flat_offset_bytes`、逻辑大小；`ZERO` extent 无文件。
- 缓存策略：GD 可常驻（2 TiB 时约 65536 GDE ×4 B = 256 KiB）；GT 按需加载，建议小 LRU（QEMU 为 16 个 L2 表）；完整扫描仅用于 open 校验/`SAFE_REPAIR`/compact，避免每次读写都 O(全盘元数据)。[S8]
- 并发：对外假定上层串行调用（现有 host media 封装串行）；插件内部至少用单句柄互斥避免并发读写破坏 GT/COW。无跨进程文件锁；同时打开两个可写句柄的损坏风险应写入文档/测试约束（与 VDI 一致）。

### 4.4 打开校验清单

以下按执行顺序列出；任何失败都必须关闭已打开句柄、释放内存，不修改镜像（`SAFE_REPAIR` 除外）。[S1][S6][S8][S10]

**A. 参数与入口**

1. `path` 非空、`out_io` 非空；`MUST_CREATE` 与 `OPEN_EXISTING`/`ALLOW_CREATE`/`READ_ONLY` 的非法组合由公共文件打开流程校验。
2. `sector_size` 仅支持 `0` 或 `512`；其他值返回 `UNSUPPORTED`，且不得创建/修改文件。
3. `MUST_CREATE` 下对主路径及所有将要生成的分段文件预检存在性；已存在返回 `ALREADY_EXISTS`，不得截断。[R1]
4. `READ_ONLY` 与 `SAFE_REPAIR`：沿用 VDI 行为（只读打开跳过写修复），或在插件文档明确返回 `UNSUPPORTED`；不要只读修改文件。

**B. 入口文件类型识别**

5. 读前 4 字节：`KDMV`（小端 `0x564d444b`）→ 可能是 monolithicSparse/独立 sparse extent；可打印文本且含 descriptor 结构 → descriptor 文件；`COWD` 仅作为 extent，不是合法主入口；其他返回 `LAYOUT_ERROR`。
6. 对 monolithicSparse 要求 `descriptorOffset != 0` 且内嵌 descriptor 可解析；`descriptorOffset==0` 的裸 sparse extent 作为主路径时拒绝（避免把 split 的 `-s001.vmdk` 当独立整盘打开）。[S1][S8]
7. 主文件大小非零、至少覆盖头部/descriptor；descriptor 文本长度设上限（建议 1 MiB；嵌入 descriptor 按 `descriptorSize` 校验且 20 sectors 内），拒绝 NUL/超长行/无界分配。[S8]

**C. Descriptor 解析**

8. 允许 BOM、空行、`#` 注释、CRLF/LF；键名大小写不敏感；descriptor 内容整体大小写不敏感按规范处理（extent 文件路径在大小写敏感系统上仍按实际路径严格解析）。[S1][S10]
9. 必需字段恰好一次：`version`、`CID`、`parentCID`、`createType`；`version` 非 1 返回 `UNSUPPORTED`；CID 必须 8 位十六进制且无溢出；`CID=ffffffff` 拒绝或按 `LAYOUT_ERROR`（不能作为普通内容 ID）。
10. `createType` 必须属于支持集合；未知/不支持类型返回 `UNSUPPORTED`；`seSparse`、raw device、加密、`changeTrackPath`/CBT 等明确返回 `UNSUPPORTED`。
11. `parentFileNameHint` 可选；值必须非空、无 NUL/换行/双引号破坏、路径策略合规；记录以备父链解析。
12. 至少一个 extent；每行解析 `Access Size Type "Filename" [Offset]`；拒绝负/零 size、错误 access、未知 type、缺失/多余字段、非法引号；所有 size 求和不得溢出且必须等于逻辑容量（逻辑容量 = 各 extent size 之和 ×512）。
13. 路径解析：相对 descriptor 所在目录；按第 2.5 节安全策略拒绝绝对路径/设备路径/逃逸路径；拒绝重复指向同一文件同一区域的歧义 extent（至少检测完全重复的 `(canonical_path, type, offset, size)`）。
14. DDB 键值解析：仅按需读取 `ddb.adapterType`、`ddb.geometry.*`、`ddb.uuid.*`；DDB UUID 支持 VirtualBox 的带连字符形式和全零形式；未知 DDB 键忽略不报错（VMware/VirtualBox 有大量可选键）。[S1][S6][S10]

**D. Extent 级校验**

15. FLAT/VMFS：
    - 文件存在且可读；`offset` 非负；`offset*512 + size*512` 不溢出且 ≤ host size；offset 建议 512 对齐；
    - `VMFS` 按 FLAT offset=0 处理；不支持写设备文件。
16. SPARSE：
    - magic `KDMV`；`version` 1/2 可写，version 3 非压缩只读/或 `UNSUPPORTED`，`>3` 拒绝；
    - `grainSize` 是 2 的幂且 >8 sectors，并设合理上限（QEMU 拒绝 >0x200000 sectors；建议对齐 QEMU 上限）；`numGTEsPerGT` 首版要求 512，拒绝 0/过大；
    - `capacity` 与 descriptor extent 扇区数一致（±边界策略需固定：建议严格相等；QEMU/VirtualBox 样本均相等）；
    - `gdOffset`/`rgdOffset` 非零、在文件范围内、不落在 header/descriptor 区域；flags bit1 时冗余目录必须存在；
    - `overHead`/首 grain 偏移不小于元数据区末尾、对齐到 grain 边界、且 host 文件覆盖到该偏移（创建后仅元数据、无数据 grain 时文件长度也至少等于首 grain 偏移）；
    - 计算 `gt_count`、`gde_sectors`、`gt_sectors`；检查 GD 中实际需要的项非零、指向的 GT 在文件内、不重叠且无重复；GT 本身不应与 GD/头部/descriptor 重叠；
    - flags 未知位：区分“可忽略兼容位”和“不支持特性”（compressed/markers 未实现则拒绝；未知 flags 建议保守 `UNSUPPORTED`）；[S1][S8]
    - 若有冗余 GD/GT，正常打开至少验证主副本；`SAFE_REPAIR`/check 再比较两份。
17. COWD/`VMFSSPARSE`：
    - magic `COWD`、version=1、header 至少 4 sectors；`gdOffset`、`numGDEntries`、`freeSector` 边界自洽；GT 4096 项；`grainSize` 1..2048 sectors；
    - 若只读支持，则校验当前实现覆盖的父链来源，不进入写路径；写/创建返回 `UNSUPPORTED`。
18. streamOptimized：
    - version/compressed/markers flags、compressAlgorithm=1、footer 在文件末尾且 EOS 正确、footer.header 与 header 一致性；只读打开，写路径 `UNSUPPORTED`。[S8]
19. ZERO extent：无文件、无 offset；读零；作为写目标时分配其他 extent 或返回 `UNSUPPORTED`（首版可只读/不创建）。

**E. GTE 与访问期校验**

20. 正常读写时按需验证 GTE：
    - `0` 合法未分配；
    - `1` 仅在 `zeroed_grain` 且 `version>=2` 时合法，否则 `LAYOUT_ERROR`；
    - `>1` 必须位于数据区、按 grain 边界对齐（按规范“each grain starts at multiple of grainSize”）、不越过 host 文件末尾；若指向元数据区/header/descriptor，拒绝。[S1][S8]
21. 完整校验（`SAFE_REPAIR`/check/测试模式）扫描全部 GTE：检测越界、与元数据重叠、重复 GTE（按实现容忍度决定是否拒绝；保守策略拒绝并记录为兼容性风险）、已分配 grain 的宿主文件截断。
22. 宿主文件在只读打开时若短于已分配 GTE 指向的末尾，返回 `LAYOUT_ERROR`；不能把缺失区域读成零（除非虚拟化层明确策略，当前应拒绝）。

**F. 父子链与安全修复**

23. 按第 2.5 节判定是否为子盘；解析 hint / DDB UUID，唯一匹配；缺失 `NOT_FOUND`，CID/UUID/容量不匹配、多候选、环、深度超限 `LAYOUT_ERROR`。
24. 父盘以其自身只读方式递归打开（父盘可以是多 extent、flat 或另一种宿主 subformat）；父链任一环节 `UNSUPPORTED` 传播为 `UNSUPPORTED`，布局错传播 `LAYOUT_ERROR`。
25. 子盘逻辑容量必须等于父盘逻辑容量；父盘只读；读取父盘失败映射为 `IO_ERROR`，不得静默补零（除父盘 GTE=0 的合法零读）。
26. `SAFE_REPAIR` 仅执行可证明项：
    - 主/冗余 GD 或单张 GT 中恰有一份结构合法、另一份不合法时，复制合法份修复；
    - 两份均合法但不同、无法确定新旧时拒绝（VMDK 无 generation）；
    - 缺失/非法 descriptor、无法推断父盘关系、容量或块表自洽性错误不做猜修；
    - 7.2.10 本地实测与 7.2.24 源码创建路径都会写出全零的 `ddb.uuid.modification` / `parentmodification`；零值不等于错误，不能强制生成。
27. 所有校验通过后填充 `out_io`：`size_bytes=逻辑容量`、读写/fill/resize/flush/close 回调、`context=context`；失败时 `out_io` 清零或保持调用方不依赖的未修改状态。[R1]

### 4.5 创建默认参数与布局

| 参数 | 默认值 | 说明/来源 |
| --- | --- | --- |
| 公开 ABI 创建类型 | `monolithicSparse` | 与 QEMU 默认、VirtualBox Standard 对应。[S8][S16] |
| `createType` | `monolithicSparse` | 单文件内嵌 descriptor。[S1] |
| descriptor `version` | 1 | QEMU/VirtualBox 默认。[S8][S16] |
| `CID` | 随机 32 位，避开 `ffffffff` | 与 VDI 一样使用系统随机源；可由 BCrypt/getrandom 生成。[S1][R2] |
| base `parentCID` | `ffffffff` | 无父。[S1] |
| grain size | 64 KiB = 128 sectors | VMDK 5.0 默认；QEMU/VirtualBox 默认。[S1][S8][S16] |
| `numGTEsPerGT` | 512 | 每张 GT 2 KiB；匹配 VMware/QEMU/VirtualBox。[S1] |
| sparse header version | 1 | zeroed_grain 内部 opt-in 时改为 2。[S1][S8] |
| flags | `0x00000003`（NL_DETECT+ RGD）；zeroed_grain opt-in 时 `0x00000007` | QEMU/VirtualBox 默认 flags bit0/1；新版本头也写换行检查字节 `0a 20 0d 0a`。[S8][S16] |
| 内嵌 descriptor | sector 1 起，20 sectors（10 KiB） | QEMU 固定 20 sectors；必须限制 descriptor 文本/路径不超过容量。[S8][S16] |
| 元数据顺序 | RGD → RGT → GD → GT → 对齐首 grain | 公式同 2.3；64 MiB 样本 RGD=21、GD=30、首 grain=128。[S8][S16] |
| 初始宿主文件大小 | `overHead * 512`（默认 64 KiB） | 不预分配数据 grain；QEMU/VirtualBox 行为一致。[S8][S16] |
| `overHead`/首 grain 偏移 | 向上对齐到 grain 边界 | 例：64 MiB 为 128 sectors。 |
| DDB 基础项 | `ddb.virtualHWVersion="4"`、`ddb.adapterType="ide"`、geo cylinders/heads=16/sectors=63、`ddb.toolsVersion="2147483647"` | 与 QEMU 默认一致；cylinders 建议按容量计算并限制在合理范围。[S8] |
| DDB UUID | 建议写 `ddb.uuid.image` 随机 UUID（8-4-4-4-12）、`ddb.uuid.parent` 等全零；子盘写父 UUID | 让 VirtualBox 能登记/识别；不改变 VMware/QEMU CID 语义。[S6][S16] |
| `zeroed_grain` | 默认关闭；内部选项可开启 | 默认关闭兼容老 VMware 和 VirtualBox 7.2；开启后版本 2 + flags bit2，可让 discard/compact 用 GTE=1 无分配表示显式零，但 VirtualBox 7.2.24 不实现 GTE=1 语义（本地样本被拒），需在文档/测试中明确该互操作限制。[S1][S8][S16] |
| split 大小 | 2047 MiB（`0x7ff00000`） | 5.0 规范示例、VirtualBox 常量；QEMU 生成 2048 MiB 时打开仍需接受。[S1][S6][S8] |
| 文件名模式 | `monolithicFlat`: `<stem>-flat.vmdk`；split sparse: `<stem>-s001.vmdk`；split flat: `<stem>-f001.vmdk` | 与 QEMU/VirtualBox 实测一致；解析时按 descriptor 实际文件名，不靠猜名。[S8][S16] |
| 对齐/容量 | 要求 `size_bytes % 512 == 0` 且非零；不要求必须是 grain 整数倍（尾 grain 可部分有效） | QEMU 仅按 512 对齐创建；VirtualBox 对非 grain 对齐有历史兼容注释；建议用 0.5/1/1.5 MiB 等样例做外部验证。[S8][S6] |
| 路径字符 | 拒绝含 `"`、CR/LF、NUL 的文件名/父路径；首版非 ASCII 建议仅 UTF-8 且经外部工具验证 | descriptor 引号和编码是常见注入/解析破坏点。[S10] |

**创建清理约定**：`MUST_CREATE`/`ALLOW_CREATE` 新建时，预先计算所有目标（descriptor、各 extent），对每个目标用排他创建；任一创建失败时只删除本次创建的路径，不删除预先存在的文件。对 split 需在创建前检查所有目标不存在，避免覆盖已有 `-s002.vmdk` 等孤立 extent。写入失败时关闭句柄并清理本次创建的文件，或至少保证不留下被误认为有效镜像的空 descriptor。[R1][R2]

### 4.6 错误映射

| 场景 | 返回码 | 依据/说明 |
| --- | --- | --- |
| 空路径、空/非法参数、错误的 open flag 组合 | `IMG_STATUS_INVALID_ARGUMENT` | 公共 ABI 语义。[R1] |
| `sector_size != 0 && != 512` | `IMG_STATUS_UNSUPPORTED` | VMDK 规范/工具均为 512 字节扇区。[S3][R2] |
| `MUST_CREATE` 目标（任一计划文件）已存在 | `IMG_STATUS_ALREADY_EXISTS` | 不得截断已有文件。[R1] |
| 主文件、extent、父盘缺失 | `IMG_STATUS_NOT_FOUND` | 区分“路径不存在”与“格式错误”。 |
| 文件打开/读取/写入/truncate/fsync 失败 | `IMG_STATUS_IO_ERROR` | 含权限、磁盘满、Windows 路径转码失败。 |
| 分配失败 | `IMG_STATUS_NO_MEMORY` | 大 GD/GT/描述符解析分配失败。 |
| 魔数错误、descriptor 缺字段/语法错误、CID 十六进制非法、extent size 和不等、非法/越界/重叠 GD/GT/GTE、截断、父子 CID/UUID/容量不匹配、多候选、环 | `IMG_STATUS_LAYOUT_ERROR` | 与 VDI 坏签名/坏布局映射一致；错误信息要带路径/字段，但不要泄露不可信路径以外内容。 |
| 未知/暂不支持的 `createType`、`seSparse`、raw device、加密、CBT、streamOptimized 写、COWD 写、只读打开写操作 | `IMG_STATUS_UNSUPPORTED` | 格式合法但能力不在范围内。 |
| `READ_ONLY` 下 write/fill/resize | `IMG_STATUS_UNSUPPORTED` | ABI 明文要求。[R1] |
| 差分盘非相同容量 resize、固定/差分盘 discard/compact | `IMG_STATUS_UNSUPPORTED` | 规则与 VDI 对齐；不要静默 no-op。 |
| 写入失败后 CID/元数据状态不一致 | 返回原始 `IO_ERROR`/`LAYOUT_ERROR`；建议再操作前拒绝或重新打开 | 若首次写后的 CID 写回失败，应标记上下文不可继续写，避免产生不可追踪修改。 |
| 父链缺失 | `NOT_FOUND`；候选存在但 CID/UUID 不匹配 | 与 VDI DIFF 错误映射一致。[R2] |
| `SAFE_REPAIR` 无法安全确认修复 | `IMG_STATUS_LAYOUT_ERROR` | 不猜修；不要返回 OK 后留坏图。 |

### 4.7 建议的内部能力接口与实现顺序

内部扩展 API（`vmdk_api.h`，不进入 `img-sdk`）按 VMDK 自身语义设计，不要求与 VDI 对齐：

- `vmdk_open_with_options(path, open_flags, options, out_io)`：`options` 可指定 `subformat`（monolithicSparse/monolithicFlat/twoGb...）、grain size、zeroed_grain、是否创建子盘、父路径或父 UUID（用于差分创建）。公开插件入口只传默认值。
- `vmdk_file_get_info`：类型、逻辑容量、grain、extent 数、CID/parentCID、DDB UUID、已分配 grain 估算。
- `vmdk_file_check_and_repair`：完整校验/安全修复结果；`flags` 明确允许修复项。
- `vmdk_file_discard_range`、`vmdk_file_compact`、`vmdk_file_resize`：按 VMDK 布局能力提供内部能力。

实现阶段与验收：

| 阶段 | 内容 | 退出条件 |
| --- | --- | --- |
| P0 | `monolithicSparse` 创建/打开/读写/fill/flush/close、基础校验、公开 ABI 接入、`.vmdk` 加载测试 | QEMU `qemu-img info/check/map`、`qemu-io` 读写通过；QEMU/VBox 能消费生成盘；`MUST_CREATE`/RO/错误映射测试通过 |
| P1 | descriptor 独立文件 + `monolithicFlat`、`twoGbMaxExtentSparse/Flat` 创建/打开；多 extent 逻辑拼接；split 命名/清理 | QEMU/VBox 互读；3 GiB 左右 split（s001/s002）样例；跨 extent 边界读写；外部工具转换对比一致 |
| P2 | 父子链：hint/CID 与 DDB UUID 两条解析；只读父链；COW；子盘创建（内部 API）；多级链/环/容量校验 | 独立构造父内容，验证未分配读父、部分写复制其余部分、整块零/显式零不回退父、父文件哈希不变；与 QEMU 生成链和 VBox 生成链交叉测试 |
| P3 | 完整检查 + 冗余 GD/GT safe repair；负向坏图样本；`zeroed_grain` 版本 2；streamOptimized 只读（可选）/COWD 只读（可选） | 坏 header/descriptor/GD/GT/截断/重叠/重复/坏 CID 全部确定性拒绝；只有单副本损坏才允许修复；外部工具无法解析的负样本不会被误判为 OK |
| P4 | 内部 discard/compact；仅稀疏基础盘/差分盘；显式零与 allocate-zero 分支 | 验证 discard 整块/部分、父盘不变、`qemu-img map` 分配变化；compact 后读写内容一致、文件缩小、重新打开正常；崩溃中间态策略有测试/文档 |
| P5 | 受限 resize：优先 `monolithicSparse` 基础盘；之后评估 flat / split；差分盘永远拒绝容量变化 | 扩容新增区间读零、旧数据保持不变；缩容丢尾部；元数据重写后 QEMU/VBox/QEMU check 接受；目标容量导致不可安全移动布局时返回 `UNSUPPORTED` |

**Resize 可行性细节**（供 P5 决策）：

- `monolithicSparse` grow：capacity/GD/GT 数量可能增加。新增 GT 可追加到宿主文件末尾并更新 GD；若 GD 扇区数需要增加，可把新的 GD/RGD 放到 EOF 并更新头部 `gdOffset/rgdOffset`（旧元数据成为不可达泄漏区，不影响读取；compact/重写可回收）。不需要移动已有 grains，但必须在更新头部前把新元数据和新 GT 写入并 flush，避免头部指向未写入区域。首版更稳妥的做法是先将新元数据写到 EOF，flush，再更新头部并 flush。[S1][S8]
- `monolithicSparse` shrink：可以仅降低 capacity、更新 descriptor/header，并把尾部不再可见的 grain 留作泄漏；宿主文件可不立即截断，留给 compact/重写。不能复用尾部 offset 的新 grain，除非维护空闲列表。该语义符合 ABI“缩容丢弃新区间之外数据”，但需测试外部工具不因文件大于逻辑容量报错（QEMU/VBox 读取以 capacity/descriptor 为准）。
- `monolithicFlat` grow/shrink：直接扩展/截断 flat extent 并改 descriptor extent 行；split flat 需增删 extent 文件和 descriptor 行，注意删除文件不可恢复、路径清理失败应返回错误。
- 差分盘：只允许 `target == current` 返回 OK；任何尺寸变化返回 `UNSUPPORTED`（父盘只读且父子容量必须一致），与 VDI DIFF 策略一致。[R2]
- QEMU 不支持 VMDK resize；VirtualBox 只支持 grow 且 7.2.10 dynamic sparse 实测 no-op、7.2.24 源码有相关路径，不能作为唯一外部验收器；验收应以新生成镜像 + 独立读取 QEMU/VBox + qemu-img check/compare 为主。[S6][S8][S16]

**Discard/compact 语义边界**：

- 固定/FLAT extent：无法释放空间，建议 discard/compact 返回 `UNSUPPORTED`（与 VDI FIXED 一致），或明确只做零填充但不承诺回收。
- 基础 sparse：整块 discard 可置 `GTE=0`（无父盘，读零），部分 discard 原地清零/必要时不分配；compact 可把全零 grain 转 GTE=0 并整理/重写压缩宿主文件。
- 差分 sparse：整块 discard 到零必须有 `GTE=1` 且启用 zeroed_grain，否则必须分配零 grain（不能置 0）；部分 discard 对 `GTE=0` 需先 COW 父 grain，再清零子区间；compact 可把与父盘相同的 grain 释放为 `GTE=0`、全零 grain 转 `GTE=1`（仅启用 zeroed_grain），否则保留零 grain 或拒绝回收。
- 这些操作都应通过内部 API 和测试验证，不进入公开 ABI；`fill_range(value=0)` 只能按普通写零语义走，不应偷偷等价于 discard。

### 4.8 主要风险与缓解

| 风险 | 严重度 | 说明/缓解 |
| --- | --- | --- |
| 只支持 hint/CID，漏掉 VirtualBox 差分链 | 高 | 同时解析 DDB UUID；判定为子盘后必须解析父盘，不能当 base 静默读零。[S6][S16] |
| 子盘整块 discard 写成 GTE=0 导致读回父盘 | 高 | 差分盘零必须 GTE=1（zeroed_grain）或分配零 grain；单测覆盖父内容非零时的 discard。[S1] |
| 没有 journal 时元数据/数据崩溃不一致 | 高 | 先写 grain/新元数据并 flush，再发布 GTE/头；冗余 GD/GT 可修复；不要承诺类似 VDI journal 的原子 compact；测试 kill 注入并明确限制。[S1][S8] |
| 不可信 descriptor 路径/绝对路径读取宿主任意文件 | 高 | 同目录/目录树下规范化 + 拒绝设备/越界路径；内部 API 才允许显式父路径。[R1][R2] |
| parentCID=ffffffff 的 VirtualBox 子盘被误判 base | 高 | 判定条件加入 DDB parent UUID；父 UUID 全零才允许无父。[S6][S16] |
| 把 QEMU discard 成功/qemu-img check 成功当作标准符合 | 中高 | 已知 QEMU no-op discard 与浅层 check/no repair；验证矩阵明确用数据/分配变化和独立解析器复核。[S9][S16] |
| 超大镜像 GT 内存/性能 | 中高 | GD 常驻、GT LRU；2 TiB 地址边界与 32 位 GTE 偏移检查；限制 descriptor/extent 数量。[S8] |
| 2 GB split 尺寸争议 | 中 | 创建 2047 MiB；打开接受 2048 MiB；不要按文件名猜 extent，严格按 descriptor。[S1][S6][S8] |
| 创建失败留下孤立 `-s###`/`-flat` 文件 | 中 | 所有目标预检存在性、记录本次创建集合、失败清理；`ALLOW_CREATE` 已有 descriptor 时直接走 open 不重建分段。 |
| COWD/stream/seSparse 需求膨胀 | 中 | 明确首版边界；只做识别/只读可选；写路径拒绝并返回明确 `UNSUPPORTED`。[S6][S8] |
| `zeroed_grain` 与 VirtualBox 7.2 不兼容 | 中 | 默认关闭；开启时文档标注仅保证 VMware/QEMU 侧，不纳入 VBox 验收；本地 7.2.10 对含 GTE=1 的 QEMU 样本报 invalid。[S6][S16] |
| 文本 descriptor 编码/引号/大小写解析漏洞 | 中 | 受限编码、长度上限、严格引号/行解析、fuzz 负样本；不把未知编码猜成 UTF-8。[S10] |
| Windows 路径与大小写/长路径 | 中 | 复用 `mkfs/formats/common/file_ops.c` 的 UTF-8→UTF-16 与 `_wfopen`/排他 `_wsopen_s`；extent 引用文件名按 descriptor 真实拼写，不强制小写。 |
| 外部工具差异造成误判 | 中 | 使用 QEMU 5.2 + VirtualBox 7.2.24 + libvmdk 三路；对每个结论标注“生产者/消费者/仅观察”；固定版本与命令输出。 |

---

## 5. Debian 11 验证矩阵与外部工具用法

### 5.1 Debian 11 环境与包版本

Debian 11（bullseye）Release 文件当前为 **11.11**（2025-08-09），Suite 标为 `oldoldstable`；官方页面说明常规安全支持到 2024-08-14、LTS 到 2026-08-31。当前日期 2026-12-26 已超过 LTS 结束日，因此“Debian 11 上可用”应理解为“旧镜像/归档包/冻结包缓存上仍可复现”，不适合作为新部署基线。[S12]

| 工具/包 | Debian 11 可用版本 | 来源 | 验证角色 | 关键限制 |
| --- | --- | --- | --- | --- |
| `qemu-utils`（`qemu-img`、`qemu-io`、`qemu-nbd`） | `1:5.2+dfsg-11+deb11u3` | Debian main [S11] | 主要生产者/消费者、NBD 导出、浅层 check、map/compare | 无 VMDK resize；无 discard 回调；`qemu-img check -r` 不支持修复；streamOptimized/COWD 只适合读。[S8][S9] |
| `libvmdk-utils`（`vmdkinfo`、`vmdkmount`） | `20200926-2` | Debian main [S11] | 独立 metadata 读取、FUSE 只读挂载、COWD/stream 读取参考 | libvmdk alpha/只读；无写入/创建/resize/repair；`vmdkmount` 依赖 FUSE 且父链自动解析有前提。[S10][S11] |
| `vmdk-stream-converter` / `python3-vmdkstream` | `0.2-7`（过渡包） | Debian main [S11] | 可选：raw → streamOptimized 生产者 | 只产出 streamOptimized；无 CLI 安装迹象（仅 Python 模块）；老代码，不能验证常规盘或读写语义。[S11] |
| VirtualBox / `VBoxManage` | Oracle 官方 bullseye 包 `7.2.24-175303~Debian~bullseye` | Oracle 下载站 [S13]；不在 Debian 11 官方仓库 | 严格消费者/生产者：Standard/Fixed/Split2G/Stream、VBox UUID 差分盘、clone 到 RAW | `--compact` 对 VMDK 不支持；resize 行为需按 7.2.24 复测；差分盘不使用 hint/parentCID，不能验证该路线。[S5][S6][S16] |
| `vboximg-mount` | 随 VirtualBox | Oracle 包 [S13] | 可选：FUSE 只读/可写入挂载、分区/文件系统检查 | 依赖 VirtualBox 运行环境和已注册介质/VM；FUSE 需要 `/dev/fuse`；比 `VBoxManage` 更重。 |
| `blkid`、`fsck.fat`、`fsck.exfat`、`ntfsfix`、`sha256sum`、`cmp`、`xxd` | Debian 11 基础/可选包 | 通用工具 | 文件系统层校验、父盘字节不变、十六进制结构核对 | 不验证 VMDK 元数据本身；用于端到端挂载/格式化联调。 |

> 注：`vmdk-stream-converter 0.2-7` 的 `debian/control` 明确 `Package: vmdk-stream-converter` 是 transitional dummy，实际安装 `python3-vmdkstream`，且 `python3-vmdkstream.install` 只安装 `usr/lib/python3*`；不要把 `vmdk-stream-converter` 当命令存在。[S11]

### 5.2 场景 × 工具验证矩阵

图例：`P` 生产者（创建/生成），`C` 消费者（打开/读取/写入），`I` 结构/元数据检查，`M` 只读挂载，`X` 适合作为负向/边界验证，`—` 不适用或会被误导。

| 验证场景 | qemu-img / qemu-io / qemu-nbd | VBoxManage / VBox | libvmdk-utils | vmdk-stream-converter | 独立/辅助检查 |
| --- | --- | --- | --- | --- | --- |
| `monolithicSparse` 基础盘创建/读写 | P/C/I；`qemu-img info/check/map`，`qemu-io write/read/flush` | P/C；`createmedium Standard`、`showmediuminfo`、`clonemedium` | I/M；`vmdkinfo`、`vmdkmount` | — | 十六进制/头字段核对；raw 参考镜像 compare |
| `monolithicFlat` 固定盘 | P/C/I；`create -o subformat=monolithicFlat`；`qemu-io` 直接写 | P/C；`createmedium Fixed`、`clonemedium` | I/M | — | 检查 `-flat.vmdk` 逻辑长度 |
| `twoGbMaxExtentSparse` | P/C/I；3 GiB 样例产生 `-s001/-s002`；跨 extent 边界读写 | P/C；`createmedium Split2G`；`showmediuminfo` | I/M | — | 检查每 extent 容量与 descriptor 行；注意 QEMU 2048 MiB vs VBox 2047 MiB |
| `twoGbMaxExtentFlat` | P/C/I；需足够磁盘空间 | P/C；`Split2G` + `Fixed` 组合 | I/M | — | 检查分文件存在、总容量、删除清理 |
| 独立 descriptor 解析/负向样本 | I/X；`qemu-img info/check` 对坏图报错 | C/X；`showmediuminfo`/clone 对坏图报错 | I/X；`vmdkinfo` 报错 | — | 自建最小负样本（坏 magic/CID/缺 extent/截断） |
| 子盘 COW：hint+parentCID 路线 | P/C/I；`qemu-img create -b base -F vmdk child`；`--backing-chain`、`qemu-io` 写未分配区 | 不推荐作为验证器：VBox 依赖自身 DDB UUID 父子链，可能不把无 VBox UUID 的 QEMU 子盘当差分盘 | M（需 parent filename；CID 校验较弱） | — | 父盘前后 sha256 不变；部分写后其余区域保持父内容 |
| 子盘 COW：VirtualBox DDB UUID 路线 | —（QEMU 看不到 hint，不能作为 COW 验证器） | P/C/I；`createmedium --diffparent`、`showmediuminfo`、`clonemedium` | 需实测：`vmdkmount` 依赖 parent filename，可能失败 | — | VBox 注册父 UUID；校验 `parentCID=ffffffff`、DDB UUID；插件需按 DDB UUID 解析 |
| `zeroed_grain` 版本 2 / 写零 | P/C/I；`create -o zeroed_grain=on`；`qemu-io write -z`；`qemu-img map` 检查 zero | X：7.2.24 未实现 GTE=1 语义；本地 7.2.10 拒绝含 GTE=1 的 QEMU 样本 | I/M | — | 检查 header version=2、flags bit2；GTE=1 在子盘不回退父；记录 VBox 互操作限制 |
| `discard` 语义 | **—**：`qemu-io discard` 成功但为 no-op；不得用退出码判定 | —：无 discard 回调 | — | — | 插件内测试 + 外部读取内容/`qemu-img map`/文件大小；必要时十六进制检查 GTE 与 grain 分配 |
| `compact` / 空间回收 | 仅间接：`qemu-img convert` 生成新盘后比较/缩小；无原位 compact | X/I：`modifymedium --compact` 应失败，确认不是静默成功 | — | — | 新盘内容 compare；文件大小；重新打开/check |
| `resize` grow/shrink | —：`qemu-img resize` 报不支持 | X/C：VBox 7.2.24 待复测；本地 7.2.10 sparse no-op、flat 成功；不能盲信 | — | — | 新容量读取、旧数据哈希、`qemu-img check/map`、VBox showmediuminfo 容量 |
| COWD / `vmfsSparse` | C/I；QEMU 可读 COWD；不创建 | —：7.2.24 不接受 `VMFSSPARSE` extent | I/M；libvmdk 支持 COWD 读取 | — | 准备 ESXi/历史样本；只读路径校验；写入应返回 `UNSUPPORTED` |
| `streamOptimized` | P（`qemu-img convert -c -O vmdk -o subformat=streamOptimized`）/C（只读）/I | P/C：`createmedium --variant Stream`；`showmediuminfo` | I/M | P：raw → streamOptimized（Python 模块） | 校验 footer/EOS/marker；确认插件拒绝随机写；与 open-vmdk 产出交叉 |
| 坏元数据安全修复 | X：`qemu-img check` 可发现部分 offset 越界，但不修复 | X：严格消费者通常拒绝坏图 | X：解析器报错 | — | 破坏主 GT/GD 仅一份、双份不一致、截断；只有可证明情形修复成功 |
| 端到端文件系统/挂载 | qemu-nbd + `blkid`/`fsck`/mount | `vboximg-mount`（FUSE） | `vmdkmount` | — | 交叉验证 mkfs 生成的 FAT/exFAT/NTFS 分区；非 VMDK 格式本身 |

### 5.3 Debian 11 命令示例

以下命令均应在测试目录执行；VirtualBox 建议用 `VBOX_USER_HOME` 指向隔离目录，避免污染现有 VM 注册表。示例按 QEMU 5.2 / VBox 7.2.24 语法，`sudo` 仅 NBD/FUSE 挂载需要。

**安装与版本冻结**

```bash
sudo apt-get update
sudo apt-get install -y qemu-utils libvmdk-utils
# vmdk-stream-converter 在 bullseye 是过渡包，实际 Python 模块在 python3-vmdkstream:
# sudo apt-get install -y python3-vmdkstream
qemu-img --version
qemu-io --version       # 若提供 --version；否则记录包版本
vmdkinfo -V
# VirtualBox 7.2.24 bullseye 包（Oracle 官方，非 Debian 仓库）:
# curl -O https://download.virtualbox.org/virtualbox/7.2.24/virtualbox-7.2_7.2.24-175303~Debian~bullseye_amd64.deb
# sudo apt-get install -y ./virtualbox-7.2_7.2.24-175303~Debian~bullseye_amd64.deb
VBoxManage --version
```

**QEMU 创建/读写/检查**

```bash
# 1) 基础盘、固定盘、split sparse、zeroed grain、streamOptimized
qemu-img create -f vmdk -o subformat=monolithicSparse base.vmdk 64M
qemu-img create -f vmdk -o subformat=monolithicFlat flat.vmdk 64M
qemu-img create -f vmdk -o subformat=twoGbMaxExtentSparse split.vmdk 3G
qemu-img create -f vmdk -o subformat=streamOptimized stream.vmdk 16M
qemu-img create -f vmdk -o subformat=monolithicSparse,zeroed_grain=on zg.vmdk 16M

# 2) 写入、刷盘、回读、map/check
qemu-io -f vmdk -c 'write -P 0x5a 0 64k' -c 'flush' -c 'read -P 0x5a 0 64k' base.vmdk
qemu-img info base.vmdk
qemu-img map --output=json base.vmdk
qemu-img check base.vmdk; echo "check_exit=$?"
qemu-img check -r all base.vmdk; echo "repair_exit=$?"   # 预期 63：不支持修复

# 3) backing child（hint + parentCID 路线）
qemu-img create -f vmdk -b base.vmdk -F vmdk child.vmdk 64M
qemu-img info --backing-chain child.vmdk
qemu-io -f vmdk -c 'read -P 0x5a 0 64k' child.vmdk

# 4) 显式零与 map 验证（zeroed_grain）
qemu-io -f vmdk -c 'write -P 0x55 0 64k' -c 'write -z 0 64k' zg.vmdk
qemu-img map --output=json zg.vmdk   # 期望该 64k 为 zero=true, data=false

# 5) 与独立生成的 raw 参考比较（不要把 convert 自身结果当唯一参考）
qemu-img compare -f vmdk -F raw base.vmdk reference.raw
```

**QEMU NBD 导出验证读路径**

```bash
sudo modprobe nbd max_part=16
sudo qemu-nbd --format=vmdk --read-only --connect=/dev/nbd0 base.vmdk
sudo qemu-io -f raw -c 'read -P 0x5a 0 64k' /dev/nbd0
sudo blkid /dev/nbd0p1 2>/dev/null || true
sudo qemu-nbd --disconnect /dev/nbd0
```

**VirtualBox（隔离配置）**

```bash
export VBOX_USER_HOME="$(mktemp -d)"
VBoxManage createmedium disk --filename "$PWD/base-vb.vmdk" --size 64 --format VMDK --variant Standard
VBoxManage createmedium disk --filename "$PWD/fixed-vb.vmdk" --size 16 --format VMDK --variant Fixed
VBoxManage createmedium disk --filename "$PWD/split-vb.vmdk" --size 3072 --format VMDK --variant Split2G
VBoxManage createmedium disk --filename "$PWD/stream-vb.vmdk" --size 16 --format VMDK --variant Stream
VBoxManage showmediuminfo disk "$PWD/base-vb.vmdk"
VBoxManage clonemedium "$PWD/base-vb.vmdk" "$PWD/clone.raw" --format RAW
# VBox UUID 差分盘；--diffparent 建议传绝对路径
VBoxManage createmedium disk --filename "$PWD/child-vb.vmdk" --format VMDK --diffparent "$PWD/base-vb.vmdk"
VBoxManage showmediuminfo disk "$PWD/child-vb.vmdk"
# 预期 VMDK 不支持 compact；resize 以 7.2.24 实测为准：
VBoxManage modifymedium disk "$PWD/base-vb.vmdk" --compact || true
VBoxManage modifymedium disk "$PWD/fixed-vb.vmdk" --resize 32 || true
```

**libvmdk（Debian 11 `20200926-2`）**

```bash
vmdkinfo base.vmdk
vmdkinfo split.vmdk
vmdkinfo child-vb.vmdk   # 观察是否输出 parent content id / parent filename
mkdir -p mnt-vmdk
vmdkmount base.vmdk mnt-vmdk &
# 访问 mnt-vmdk/<挂载文件> 或挂载点下的卷文件；完成后 fusermount -u mnt-vmdk
```

**streamOptimized 生产者（可选）**

```bash
# Debian 11 的 python3-vmdkstream 只装模块；从包/源码取得 VMDKstream.py 或用 QEMU/VBox 更稳定
python3 - <<'PY'
import VMDKstream
VMDKstream.convert_to_stream('disk.raw', 'disk-stream.vmdk')
PY
# 更推荐的现代/固定版本生产者：
qemu-img convert -f raw -O vmdk -o subformat=streamOptimized disk.raw qemu-stream.vmdk
```

### 5.4 如何确认“符合标准”而不是“碰巧被某个工具接受”

建议做分层验证，并保留每层原始输出/版本：

1. **结构层（独立于读写引擎）**：
   - `qemu-img info --output=json` 读取 `create type`、CID、父 CID、extents、cluster size；`qemu-img map --output=json` 看逻辑区间是否映射/零/回退 backing。
   - `vmdkinfo` 作为第二解析器读取类型、容量、CID、parent CID、parent filename；对 monolithicSparse 还应用 `xxd -l 512` 核对头字段和 flags/offset。
   - 注意 QEMU 的 `info` 会隐藏部分 DDB/扩展字段，不能替代完整 descriptor 校验。
2. **数值层（逻辑内容）**：
   - 用独立 `qemu-io -f raw` 或确定性数据生成工具构造相同内容的 raw 参考，再用 `qemu-img compare` 比较；不要只比较“VMDK 转出的 raw 再转回 VMDK”。
   - 覆盖：单 sector、非 grain 对齐写、跨 grain、跨 extent 边界、尾部非整数 grain、整块/部分零写。
3. **COW 层**：
   - 父盘写固定非零模式并记录 sha256；创建子盘后：未分配区读父值、子盘部分写后其余字节仍为父值、整块写非零不回退父、整块 discard/零写后读零（启用 zeroed_grain 时必须读零而不是父值）。
   - 记录写前后父盘 sha256/大小/mtime 不变化（mtime 可能因只读访问不变；至少 hash 不变）。
4. **互操作层（双向）**：
   - 本插件生成 → QEMU 5.2 `info/check/map/io/convert` 与 VirtualBox 7.2.24 `showmediuminfo/clonemedium` 读取；
   - QEMU 生成 → 本插件读取/写入；
   - VirtualBox 生成（Standard/Fixed/Split2G/Stream/差分）→ 本插件读取；VBox 差分要按 DDB UUID 规则验证；
   - QEMU/VBox 生成 → 本插件写出新盘后，再回到外部工具验证，避免闭环保真。
5. **负向层**：
   - 构造坏图并断言错误码：坏 magic → `LAYOUT_ERROR`；缺失 extent/父盘 → `NOT_FOUND`；坏 GD/GT 偏移/重叠/截断 → `LAYOUT_ERROR`；未知 createType/版本/加密/CBT/stream 写/COWD 写 → `UNSUPPORTED`；`MUST_CREATE` 已存在 → `ALREADY_EXISTS`；只读写 → `UNSUPPORTED`；父 CID/UUID 不匹配/多候选/环 → `LAYOUT_ERROR`。
   - 对安全修复测试：仅损坏主 GD 或主 GT 且冗余副本合法时修复；两份都合法但不同、两份都坏、descriptor 坏、截断数据区时拒绝且不改文件。
6. **持久化层**：
   - `flush` 后关闭再用独立进程/工具读取；在测试 VM 上做写入过程中 `kill -9` 的崩溃注入，再用 QEMU check/本插件 open 观察；由于 VMDK 没有标准 journal，要明确哪些崩溃窗口可能留下泄漏 grain 或需要 safe repair。

**已知会造成假阳性的工具行为**：

- `qemu-io -c discard` 在无 `bdrv_co_pdiscard` 的驱动上返回成功但实际不改数据/分配；必须检查内容和 `qemu-img map`/GTE。[S9][S16]
- `qemu-img check -r all` 对 VMDK 会以退出码 63 表示不支持修复；不要把它解读为镜像损坏已修复。干净盘 `qemu-img check` 退出 0 也只说明浅层 check 未发现 offset 越界，不证明 descriptor/GTE 语义全对。[S8][S16]
- `VBoxManage modifymedium --resize` 可能返回进度/退出 0 但没有实际改变 dynamic sparse 容量（7.2.10 本地观察），必须用 `showmediuminfo` + descriptor/header 复核。[S16]
- `vmdkmount` 成功打开不代表 CID 校验正确；其 CLI 自动父链逻辑不严格比较 `parentCID`。应结合 `vmdkinfo` 和插件校验。[S10]

### 5.5 本地补充实测记录（非 Debian 11 结果）

本地 Windows 环境测试（仅作行为交叉核对，不替代 Debian 11 矩阵）：[S16]

- `qemu-img version 10.1.0`：
  - `monolithicFlat` 创建生成 `<stem>.vmdk` 与 `<stem>-flat.vmdk`，descriptor 为 `FLAT ... 0`。
  - `twoGbMaxExtentSparse 3G` 生成 2 GiB + 1 GiB 两个 `-s###` extent。
  - backing child 写 `parentFileNameHint="base.vmdk"`，`parentCID` 等于父当前 CID；写父后子读取未分配区报 `Invalid argument`。
  - `qemu-img resize` 报“does not support resize”；`qemu-img check -r all` 退出 63。
  - `qemu-io discard` 返回成功但读回仍为原数据，`qemu-img map` 仍显示已分配。
  - `zeroed_grain=on` + `write -z` 后 map 显示 `zero=true, data=false`；`streamOptimized` 第二次覆盖已分配 cluster 报 I/O error。
  - 用 VirtualBox 7.2.10 打开含 GTE=1 的 QEMU `zeroed_grain` 样本（`clonemedium` 到 RAW）失败，报“can't be used as the requested device type (HDD, detected invalid)”，与 VBox 7.2.24 源码未处理 GTE=1 的结论一致。
- `VBoxManage 7.2.10r174163`（隔离 `VBOX_USER_HOME`）：
  - Standard 生成 VMDK4 header：version 1、flags 3、grain 128、desc sector 1 长度 20、RGD=21、GD=30、首 grain 偏移 128；descriptor 带 `ddb.uuid.*`。
  - `--diffparent` 生成子盘：`parentCID=ffffffff`、无 `parentFileNameHint`，仅 `ddb.uuid.parent` 指向父的 `ddb.uuid.image`。
  - `--compact` 报 `VBOX_E_NOT_SUPPORTED`；Fixed 16→32 MB resize 成功；Standard 64→128 MB `--resize` 返回 0 但容量仍为 64 MB（7.2.10 行为，7.2.24 需复测）。
  - Split2G 3072 MB 生成 `4192256` + `2099200` sectors（2047 MiB + 剩余），而非 QEMU 的 2 GiB 切分。

---

## 6. 不确定项与待实测清单

1. **VMware 5.0 官方入口失联**：旧 VMware URL 404，Broadcom `vdc-download` 401；本报告依赖官方 VMware `open-vmdk` 仓库内同文件 PDF。PDF 内未直接显示日期，2011-12-20 来自 NISP 书目。[S1][S14][S15]
2. **VMDK 5.0 与 1.1 的细节差异**：本报告交叉使用 5.0（zeroed-grain/stream/COWD）和 1.1（冗余 GD/GT 布局/字段说明）；对 5.0 未明确覆盖的边缘字段（如非标准 marker type 4、部分新式 delta 变体）不作强断言。VirtualBox 源码注释提到近期 vSphere stream 镜像出现未文档化的 marker 4。[S6]
3. **VirtualBox 7.2.24 dynamic sparse resize**：7.2.24 源码含 `vmdkResize` sparse 分支，但手册称 `--resize` 仅 VDI/VHD，7.2.10 实测 dynamic sparse 为 no-op；需在 7.2.24 Debian 11 上运行并对比 header/descriptor，再决定是否把 VBox 作为 grow 验收器。[S5][S6][S16]
4. **VirtualBox 子盘与 QEMU 互操作**：VirtualBox 生成子盘无 `parentFileNameHint`/有效 `parentCID`；本插件可按 DDB UUID 支持打开，但 QEMU 本身无法打开该 VBox 子盘链。若产品要求“本插件生成子盘必须同时被 QEMU 和 VBox 打开”，需要额外验证 VBox 是否接受带 hint + DDB UUID 的混合 descriptor（本报告未在 7.2.24 上实测）。[S6][S8][S16]
5. **父盘路径策略**：VMware 规范允许相对路径 hint，实际镜像可能含 `../` 或绝对路径；本报告建议默认限制在子盘目录树内以降低不可信镜像风险，这会牺牲部分外部镜像兼容性。需产品确认是否提供内部显式放宽选项。
6. **GTE 重复共享是否合法**：规范未明确禁止两个逻辑 grain 指向同一物理 grain（去重/快照稀疏化可能出现）；QEMU 不检查重复，libvmdk/规范也未给出可依赖结论。保守拒绝可能误伤罕见合法镜像；建议先作为“完整检查告警/拒绝可由配置放宽”的待定项，并用真实样本验证。
7. **descriptor 非 UTF-8 编码**：libvmdk 记录的 GBK/Big5/Shift_JIS/windows-1252 兼容性未在 VMware/QEMU/VBox 上做本报告实测；首版建议拒绝未知编码。[S10]
8. **`uncleanShutdown` 的崩溃恢复语义**：规范描述了字段用途，但没有规定标准恢复算法/冗余副本优先级；VirtualBox/QEMU 行为也不一致（QEMU 基本不维护该字段用于恢复）。本报告建议先维护字段/不自动猜修，不假设它能替代 journal。[S1][S6][S8]
9. **COWD 写支持与 `parentGeneration`/`freeSector` 语义**：5.0 规范字段说明有限，libvmdk 也标注未知/TODO；不建议实现写路径，若未来需要 ESXi 旧 delta 写入需单独取证和样本。[S1][S10]
10. **streamOptimized 读兼容范围**：QEMU/VBox/open-vmdk 对 marker/footer/压缩实现存在版本差异；首版可只识别并返回 `UNSUPPORTED`，待外部样本齐全后再开只读。[S4][S6][S8]
11. **QEMU master 与 5.2 的差异**：本报告以 5.2 为 Debian 11 基线，同时核对了 master 的增量实现与行为（例如 seSparse 在 5.2 已存在且只读，master 仍只读）；不能把 master 的其他增量能力当作 Debian 11 可用能力。[S8][S11]
12. **本地 Windows 实测不能替代 Debian 11 Linux/FUSE/NBD 实测**：特别是 `qemu-nbd` 内核模块、`vboximg-mount` 的 FUSE/VBoxSVC 权限、Debian 11 VirtualBox 7.2.24 包依赖，需在目标 VM 上按第 5 节矩阵执行并留档。[S12][S13][S16]

---

## 7. 来源、版本与可信度

| ID | 资料 | URL | 版本/日期 | 可信度 | 用途/备注 |
| --- | --- | --- | --- | --- | --- |
| S1 | VMware Technical Note, Virtual Disk Format 5.0（ESXi and Hosted Products），VMware 官方 `open-vmdk` 仓库内 PDF | https://github.com/vmware/open-vmdk/blob/master/vmdk_50_technote.pdf | VDDK 5.0；书目日期 2011-12-20（[S14]）；PDF 14 页 | A（官方文档；经 VMware 官方 OSS 仓库获取） | descriptor、createType、sparse/zeroed-grain、COWD、streamOptimized |
| S2 | VMware Technical Note, Virtual Disk Format 1.1 | https://www.efda.gov.et/wp-content/uploads/2019/03/vmdk_specs.pdf | Revision 20071113, Version 1.1, Item NP-ENG-Q205-099 | A-**（官方文档文本；第三方镜像，建议与 S1/S3 交叉）** | 冗余 GD/GT、2 GB 示例、COWD 头、stream 布局 |
| S3 | VMware VDDK 6.0 Programming Guide | https://s3-us-west-1.amazonaws.com/ptab-filings/IPR2024-01191/1055 | EN-001430-04，2016（VDDK 6.0） | A-（官方文档；第三方归档镜像） | 磁盘类型、streamOptimized 不支持随机读写、Grow/Shrink、版本说明 |
| S4 | VMware `open-vmdk` 官方仓库（README、`vmdk/sparse.c`、规范 PDF） | https://github.com/vmware/open-vmdk | tag `v0.3.13`（2026-01-21）；master commit `bca94765ad5e8b1abbf42850629c3cf3db14b9b8`（2026-12-09） | A | streamOptimized 写入参考、规范 PDF 来源 |
| S5 | Oracle VirtualBox 7.2 User Manual（Storage、VBoxManage） | https://www.virtualbox.org/manual/topics/storage.html ；https://www.virtualbox.org/manual/topics/vboxmanage.html | Release 7.2 / 7.2.24（2026-12-15），访问 2026-12-26 | A | VMDK 支持宣称、变体、compact/resize 文档口径、vboximg-mount |
| S6 | Oracle VirtualBox 7.2.24 完整源码包（`src/VBox/Storage/VMDK.cpp`、`VD.cpp`、`include/VBox/vd.h`） | https://download.virtualbox.org/virtualbox/7.2.24/VirtualBox-7.2.24.tar.bz2 | 7.2.24，2026-12-15 | A | 实际支持的 extent 类型、默认布局、DDB UUID 差分、无 discard/compact、resize 源码 |
| S7 | QEMU `qemu-img` 文档（master 与 v5.2） | https://www.qemu.org/docs/master/tools/qemu-img.html ；https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/tools/qemu-img.rst | master 11.2.50（2026-12-26 访问）；v5.2.0（2020-12-08） | A | qemu-img 命令、check/convert/resize 说明 |
| S8 | QEMU `block/vmdk.c`（v5.2.0 与 master） | https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/vmdk.c ；https://gitlab.com/qemu-project/qemu/-/blob/master/block/vmdk.c | v5.2.0 commit `553032db...`（2020-12-08）；master commit `90f51020...`（2026-12-26） | A | 创建/打开/写零/CID/check/seSparse/限制等源码行为 |
| S9 | QEMU `block/io.c`、`qemu-io-cmds.c`（v5.2.0） | https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/io.c ；https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/qemu-io-cmds.c | v5.2.0 | A | discard 无回调时返回成功/不执行，qemu-io discard 行为 |
| S10 | libyal/libvmdk（README、格式 asciidoc、`include/libvmdk.h.in`、`vmdktools`） | https://github.com/libyal/libvmdk ；https://github.com/libyal/libvmdk/blob/main/documentation/VMWare%20Virtual%20Disk%20Format%20(VMDK).asciidoc | main commit `72e6c059...`（2026-12-17）；tag `20260714`；文档版本 0.0.15（2022-10） | B+（逆向/alpha，只读） | 只读访问能力、COWD/stream 细节、vmdkinfo/vmdkmount 行为 |
| S11 | Debian Sources 包元数据与 control | https://sources.debian.org/api/src/qemu/ ；https://sources.debian.org/src/libvmdk/20200926-2/ ；https://sources.debian.org/src/vmdk-stream-converter/0.2-7/ | API 返回 qemu `1:5.2+dfsg-11+deb11u3`（该安全更新版本在 Sources 的按版本页面未建档，故以 API 为准）；libvmdk `20200926-2`；vmdk-stream-converter `0.2-7` | A（包元数据） | Debian 11 工具版本、包内容、过渡包事实 |
| S12 | Debian 11 发布与支持状态 | https://www.debian.org/releases/bullseye/ ；https://deb.debian.org/debian/dists/bullseye/Release | 11.11；Release Date 2025-08-09；LTS 至 2026-08-31 | A | 环境时效性、oldoldstable 状态 |
| S13 | Oracle VirtualBox 7.2.24 Debian 11 包下载 | https://download.virtualbox.org/virtualbox/7.2.24/virtualbox-7.2_7.2.24-175303~Debian~bullseye_amd64.deb | 7.2.24-175303~Debian~bullseye，2026-12-15 | A（官方包存在性） | Debian 11 非仓库安装路径；下载 HEAD 200 |
| S14 | NISP 书目条目 `vmware-vdk50` | https://nisp.nw3.dk/standard/vmware-vdk50.html | 记录日期 2011-12-20；最后更新 2024-04-12 | C（书目索引） | 仅确认 5.0 规范日期和官方 URI 线索 |
| S15 | Broadcom Community: Where can I download the Virtual Disk Format Specification VDMK 5.0? | https://community.broadcom.com/vmware-code/discussion/where-can-i-download-the-virtual-disk-format-specification-vdmk-50 | 帖子 2022-09-30 | C（社区） | 只作官方规范下载困难背景，不用于技术语义 |
| S16 | 本地交叉实测记录（QEMU 10.1.0；VirtualBox 7.2.10r174163；仓库代码阅读） | 本地命令输出（2026-12-26） | QEMU 10.1.0；VBox 7.2.10r174163 | A（仅本地观察） | 验证 QEMU discard/resize/check/CID、VBox 差分 parentCID/UUID/compact/resize 表现；不代表 Debian 11 |
| R1 | 仓库公开 ABI 文档与头文件 | `docs/public/img-sdk.md`；`mkfs/include/img/img_io.h`；`mkfs/include/img/img_plugin.h`；`mkfs/include/img/img_status.h` | 仓库基线 `a5ac61f3...` | A（仓库内现行契约） | `img_io`、打开标志、状态码、加载规则 |
| R2 | 仓库 VDI 实现与文档 | `docs/projects/mkfs/vdi.md`；`mkfs/formats/vdi/*.c/*.h`；`mkfs/formats/common/file_ops.*` | 仓库基线 `a5ac61f3...` | A（仓库现状） | 模块拆分、错误映射、父子链、safe repair/discard/compact/resize 参照 |
| R3 | 仓库 mkfs 文档 | `docs/projects/mkfs/mkfs.md`；`mkfs/tests/CMakeLists.txt`；`mkfs/tests/vdi_tests.cpp` | 仓库基线 `a5ac61f3...` | A | 后续格式计划、测试接入方式 |

---

### 附：一句话决策建议

先把 **monolithicSparse 单文件基础盘** 做成可被 QEMU 5.2、VirtualBox 7.2.24 独立读取/转换的稳定实现；紧接着做 **descriptor + 多 extent**；父子盘阶段必须同时处理 **hint/parentCID 和 VirtualBox DDB UUID 两条路线**，并把 **差分盘写零不能写 GTE=0** 作为硬性不变量。discard/compact/resize 作为插件内部、可关闭、后置的能力推进，验证时始终用“内容/分配/父盘哈希”而不是外部工具的成功退出码作为最终依据。[S1][S6][S8][S16]
