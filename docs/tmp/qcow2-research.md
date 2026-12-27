# QCOW2 镜像格式调研与第一方 mkfs 插件范围建议

> 调研日期：2026-12-27  
> 目标环境：Debian VM 上的 QEMU 5.2（`qemu-img` / `qemu-io` / `qemu-nbd` / libqcow / libguestfs）以及 Windows 上的 QEMU 工具链。  
> 本文只从 QCOW2 规范与实现自身的概念（header、cluster、L1/L2、refcount、backing、snapshot、bitmap）出发设计方案，不参考、不沿用本仓库其他镜像格式的已有实现或结构。  
> 本文不包含实现代码；第 7 节的 shell 命令是外部验证步骤，不是插件实现。

## 目录

- [0. 调研方法、来源分级与版本基线](#0-调研方法来源分级与版本基线)
- [1. 格式总览：v1 / v2 / v3 与布局](#1-格式总览v1--v2--v3-与布局)
- [2. Header、feature bits 与 header extensions](#2-headerfeature-bits-与-header-extensions)
- [3. Cluster、L1/L2、refcount 与容量边界](#3-clusterl1l2refcount-与容量边界)
- [4. 各项功能语义与兼容性](#4-各项功能语义与兼容性)
- [5. 推荐的第一方 QCOW2 领域模型](#5-推荐的第一方-qcow2-领域模型)
- [6. 恶意/损坏镜像的元数据校验与安全边界](#6-恶意损坏镜像的元数据校验与安全边界)
- [7. 外部互操作验证方案](#7-外部互操作验证方案)
- [8. 分阶段支持范围与明确不支持项](#8-分阶段支持范围与明确不支持项)
- [9. 摘要与推荐实现范围](#9-摘要与推荐实现范围)
- [10. 参考来源与引用位置](#10-参考来源与引用位置)

---

## 0. 调研方法、来源分级与版本基线

### 0.1 来源分级

QCOW2 没有 IETF/ISO 式的独立标准组织规范；实际工作中以 QEMU 源码树里的 `docs/interop/qcow2.txt`（新版已改为 `qcow2.rst`）作为事实规范（de facto specification），以 QEMU `block/qcow2*.c` 作为一致性参考实现。第三方文档（如 libqcow 的 asciidoc）是社区逆向/整理文档，适合交叉验证和样本解析，但不能覆盖 QEMU 规范，且其中存在未完成章节与不精确之处。

本文把结论分为三类，并在正文中显式标注：

| 标记 | 含义 | 例子 |
| --- | --- | --- |
| **【规范】** | QEMU `docs/interop/qcow2*` 明确要求或定义的数据布局/语义 | magic、字段偏移、L1/L2 位布局、feature bit 含义 |
| **【实现】** | QEMU 源码或 `qemu-img`、`libqcow`、`libguestfs` 的实际行为，可能比规范更严或更松 | QEMU 的 32 MiB L1 / 8 MiB refcount table 上限；`qemu-img create` 将非 512 对齐大小向上取整；QEMU 5.2 与 master 的检查差异 |
| **【社区/惯例】** | 工具链约定、社区文档、测试习惯 | 默认 64 KiB cluster、默认 v3、相对 backing 路径、离线 `qemu-img convert` / `virt-sparsify` 紧凑化 |
| **【建议】** | 本文对第一方 mkfs 插件给出的工程决策 | 第一阶段仅做 standalone 空镜像；backing 路径白名单；禁止自动修复 |

### 0.2 版本基线与来源 URL

1. **QEMU 5.2.0（目标 VM）**：GitLab tag `v5.2.0`
   - `docs/interop/qcow2.txt`：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt>
   - `docs/tools/qemu-img.rst`：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/tools/qemu-img.rst>
   - `block/qcow2.h`：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.h>
   - `block/qcow2.c`：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c>
   - `block/qcow2-cluster.c`：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2-cluster.c>
   - `block/qcow2-refcount.c`：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2-refcount.c>
   - `block/qcow2-snapshot.c`：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2-snapshot.c>
   - `block/qcow2-bitmap.c`：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2-bitmap.c>
   - `block/qcow.c`（旧 QCOW v1）：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow.c>
   - `block.c`（backing 路径解析）：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block.c>
   - `crypto/block-qcow.c`（旧 AES 实现）：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/crypto/block-qcow.c>
2. **QEMU 官方最新文档（master）**：渲染页对应 QEMU 11.2.50，用于核对最新措辞与新增检查
   - QCOW2 规范：<https://www.qemu.org/docs/master/interop/qcow2.html>
   - `qemu-img`：<https://www.qemu.org/docs/master/tools/qemu-img.html>
   - `qemu-nbd`：<https://www.qemu.org/docs/master/tools/qemu-nbd.html>
   - Live block operations：<https://www.qemu.org/docs/master/interop/live-block-operations.html>
   - QEMU block drivers reference：<https://www.qemu.org/docs/master/system/qemu-block-drivers.html>
3. **QEMU master 源码**（用于指出 5.2 之后新增的检查）：
   - <https://gitlab.com/qemu-project/qemu/-/blob/master/block/qcow2.c>
   - <https://gitlab.com/qemu-project/qemu/-/blob/master/block/qcow2-refcount.c>
   - <https://gitlab.com/qemu-project/qemu/-/blob/master/block/qcow2-bitmap.c>
4. **社区实现/样本/文档**：
   - libqcow（LGPL-3.0，社区实现与工作文档）：<https://github.com/libyal/libqcow>
   - libqcow QCOW 文档：<https://github.com/libyal/libqcow/blob/main/documentation/QEMU%20Copy-On-Write%20file%20format.asciidoc>
   - libqcow `qcowinfo` 工具源码：<https://github.com/libyal/libqcow/blob/main/qcowtools/qcowinfo.c>
   - libguestfs `virt-sparsify`：<https://libguestfs.org/virt-sparsify.1.html>
   - libguestfs `virt-format`：<https://libguestfs.org/virt-format.1.html>
5. **本地实测样本**：Windows 主机上的 `qemu-img version 10.1.0 (v10.1.0-12094-g5fa1466eb8-dirty)` 与 `qemu-img check` / `qemu-img info` / 手工解析 header 的结果。实测结果仅用于说明【实现】行为，不替代规范。

> **注意（来源间已知差异）**：QEMU `qcow2.txt`/`qcow2.rst` 的 AES 小节写的是 “The AES cipher, in CBC mode, with 256 bit keys.”，但 `qemu-img.rst` 写的是 128-bit AES-CBC，且 QEMU 实现使用 16 字节 key、`QCRYPTO_CIPHER_ALG_AES_128`（见第 4.7 节）。这属于规范文档本身的文字错误，不能据此实现 256-bit AES-CBC。

---

## 1. 格式总览：v1 / v2 / v3 与布局

### 1.1 磁盘单位与总体布局

【规范】QCOW2 把所有空间分配抽象为固定大小的 host cluster；guest 虚拟盘也按相同大小的 guest cluster 划分。所有多字节整数采用 **大端序**。

> “A qcow2 image file is organized in units of constant size, which are called (host) clusters. A cluster is the unit in which all allocations are done, both for actual guest data and for image metadata.”  
> “All numbers in qcow2 are stored in Big Endian byte order.”  
> — QEMU 5.2 `docs/interop/qcow2.txt` L3-L9，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt#L3>

典型逻辑布局（【规范】+【实现】；具体偏移不是规范强制的，只要满足对齐、互不重叠和引用关系即可）：

```text
[cluster 0]  Header（+ 可选 header extensions + 可选 backing file name）
             ├── L1 table（可跨多个连续 cluster，起始 cluster 对齐）
             ├── Refcount table（可跨多个连续 cluster，起始 cluster 对齐）
             ├── Refcount blocks（每个恰好 1 个 cluster）
             ├── Snapshot table（可选，连续区域，起始 cluster 对齐）
             ├── L2 tables（每个恰好 1 个 cluster）
             ├── Guest data clusters（普通/零/压缩/外部数据等）
             ├── Persistent bitmap directory / bitmap tables / bitmap data（可选）
             └── LUKS header clusters（仅在 crypt_method=2 时由扩展指针引用）
```

【社区】libqcow 文档把组成概括为 header、header extensions、L1 table、refcount table、refcount blocks、snapshot headers、L2 tables 与数据 clusters，并说明 “QCOW (version 1) and QCOW2 (version) are sometimes considered even as separate image formats, where version 3 is considered as an extended version of QCOW2.”  
— <https://github.com/libyal/libqcow/blob/main/documentation/QEMU%20Copy-On-Write%20file%20format.asciidoc>（Overview 节）

### 1.2 版本差异总表

| 维度 | QCOW v1（旧 `qcow` 驱动） | QCOW2 v2（`compat=0.10`） | QCOW2 v3（`compat=1.1`，默认） |
| --- | --- | --- | --- |
| magic | `QFI\xfb` | `QFI\xfb` | `QFI\xfb` |
| header 长度 | 48 字节（固定） | 72 字节（固定） | 至少 104 字节；QEMU 默认写 112 字节 |
| 版本字段 | 1 | 2 | 3 |
| 关键字段 | 含 `mtime`、1 字节 `cluster_bits`、1 字节 `l2_bits`、`l1_table_offset`；无 refcount table/snapshot table 字段 | 20-31 `size`；36-39 `l1_size`；40-47 L1 offset；48-71 refcount/snapshot 指针；无 feature 字段 | 在 v2 72 字节基础上增加三个 64-bit feature mask、`refcount_order`、`header_length`、`compression_type` 及可选字段 |
| cluster 大小 | QEMU 限制 512 B–64 KiB；`l2_bits` 表大小 512 B–64 KiB | 2^`cluster_bits`，规范最小 512 B；QEMU 最大 2 MiB | 同 v2；启用 Extended L2 时最小 16 KiB |
| 引用计数 | **没有 refcount**；不支持多快照共享同一个 cluster | 仅 16-bit refcount（`refcount_order` 隐式 4） | `refcount_bits = 1 << refcount_order`，`refcount_order` 0–6（QEMU 创建选项接受 1/2/4/8/16/32/64 位） |
| 零 cluster 标志 | 无（L1/L2 无 zero 语义） | 无；v2 的 L2 bit 0 必须为 0 | 有（标准 L2 descriptor bit 0；ext L2 改用子 cluster bitmap） |
| 内部快照 | 无；所谓快照是外部 backing 文件覆盖层 | 支持（snapshot table + 非活动 L1） | 支持；v3 快照 extra data 至少包含 disk size 等字段 |
| 压缩 | zlib 压缩；bit 63 表示压缩 | zlib/deflate 压缩；L2 bit 62 | deflate（zlib 实现命名）或 zstd；zstd 需 incompat bit 3 + `compression_type=1` |
| 加密 | AES（旧，已不推荐） | AES；理论上也可用扩展字段 | AES（旧，已不推荐）、LUKS（`crypt_method=2` + FDE header extension） |
| 扩展/新特性 | 无 | header extensions 可存在于 72 字节之后（如 backing format） | feature bits、feature name table、bitmaps、lazy refcounts、external data file、extended L2、zstd |
| QEMU 读支持 | 仅旧 `qcow` 驱动读取 version=1 | `qcow2` 驱动读取 version=2 | `qcow2` 驱动读取 version=2/3；`qcow2` 驱动不读 version=1 |
| 第一阶段建议 | **明确不支持**（可识别并提示用 `qemu-img convert` 迁移） | **支持**最小 standalone 空镜像（显式开启，非默认） | **支持**最小 standalone 空镜像（默认输出） |

依据与原文：

- v1 48 字节 header、字段与 QEMU 限制见 `block/qcow.c` L47-L66、L143-L176、L851-L890：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow.c#L47>；QEMU 的旧 `qcow` 驱动明确检查 `header.version != QCOW_VERSION` 并提示 v2/v3 应使用 `qcow2` 驱动。<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow.c#L148>
- QEMU 5.2 `qcow2` 驱动只接受 `version` 2 或 3：`if (header.version < 2 || header.version > 3) ... "Unsupported qcow2 version"`，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L1330>。
- `qemu-img` 文档说明 `compat=0.10` 是 “traditional image format that can be read by any QEMU since 0.10”，`compat=1.1` 启用只有 QEMU 1.1 及更新版本能理解的扩展，且 **1.1 是默认值**；其中特别提到 zero clusters：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/tools/qemu-img.rst#L774>。
- v2 的 `header_length` 和 `refcount_order` 在 QEMU 打开时被直接赋值为 72 和 4：`header.refcount_order = 4; header.header_length = 72;`，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L1351>。
- v3 的 `qcow2_co_create` 对 v2 限制 `refcount_bits == 16`、禁用 lazy refcounts、external data、非 zlib 压缩、extended L2：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L3471>、<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L3435>、<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L3510>、<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L3525>。
- 旧 `qcow` 在 `qemu-img` 文档中被归入 “Other” 兼容格式，主要用途是转换，不是新建 VM 的首选：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/tools/qemu-img.rst#L870>。

### 1.3 v2 ↔ v3 兼容与降级约束

【实现】QEMU 5.2 的 `qemu-img amend -o compat=0.10` 可将 v3 降级为 v2，但有严格前提（`qcow2_downgrade()`）：

1. `refcount_order == 4`（即 16-bit refcount）；否则 `-ENOTSUP`。
2. 不允许 external data file。
3. 若存在内部快照，每个快照的 `vm_state_size` 不得超过 32-bit，且快照记录的 `disk_size` 必须等于当前虚拟盘大小；否则拒绝降级。
4. 不允许任何 `incompatible_features` 位（dirty 会先尝试清理；其余直接拒绝）。
5. 兼容 feature 和 autoclear feature 会被清零。
6. 必须先把所有 zero cluster 展开为真实数据 cluster（`expand_zero_clusters_in_l1`），因为 v2 没有 zero 标志。

源码：`qcow2_downgrade()`，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L5225>；zero cluster 展开函数见 <https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2-cluster.c#L2135>。

【建议】第一方 mkfs 不应实现 `amend`/在线升降级；第一阶段只生成已经满足 v2 或 v3 各自最小 profile 的镜像，避免“先生成 v3 再降级”的复杂性。

---

## 2. Header、feature bits 与 header extensions

### 2.1 Header 字段逐项表

【规范】QEMU 5.2 `docs/interop/qcow2.txt` L13-L186 给出字段定义；下表把偏移、宽度、语义、校验边界和来源列在一起。所有字段大端。

| 偏移 | 大小 | 字段 | v2 | v3 | 语义与边界 | 来源 |
| --- | --- | --- | --- | --- | --- | --- |
| 0 | 4 | `magic` | ✓ | ✓ | `"QFI\xfb"` = `0x514649fb` | qcow2.txt L13-L16；<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt#L13> |
| 4 | 4 | `version` | 2 | 3 | 合法值仅 2、3；其他值拒绝；v1 属于旧 `qcow` 驱动 | qcow2.txt L18-L21；qcow2.c L1330 |
| 8 | 8 | `backing_file_offset` | ✓ | ✓ | backing 文件名在文件中的字节偏移；无 backing 时为 0；必须在第一个 cluster 内；与 raw external data 不兼容 | qcow2.txt L23-L29；qcow2.c L1390、L1686 |
| 16 | 4 | `backing_file_size` | ✓ | ✓ | backing 名长度，字节；无 backing 时未定义；**不得超过 1023 字节**；不保证 NUL 结尾 | qcow2.txt L31-L34；qcow2.c L1688 |
| 20 | 4 | `cluster_bits` | ✓ | ✓ | `cluster_size = 1 << cluster_bits`；规范最小 9（512 B）；QEMU 实现最大 21（2 MiB）；ext L2 时至少 14（16 KiB） | qcow2.txt L36-L47；qcow2.h L108-L109 |
| 24 | 8 | `size` | ✓ | ✓ | guest 虚拟盘字节数；QEMU 创建/截断要求 512 的倍数，打开时按 `total_sectors = size / 512` 向下取整；QEMU 创建路径会先 `ROUND_UP(..., 512)` | qcow2.txt L49-L58；qcow2.c L1503、L3404、L3844 |
| 32 | 4 | `crypt_method` | ✓ | ✓ | 0=无；1=AES；2=LUKS；其他值不在规范内 | qcow2.txt L60-L65 |
| 36 | 4 | `l1_size` | ✓ | ✓ | 活动 L1 表项数；表字节数 = `l1_size * 8`；QEMU 校验表大小不超过 32 MiB；必须足以覆盖 `size` | qcow2.txt L67-L70；qcow2.c L1545、L1564 |
| 40 | 8 | `l1_table_offset` | ✓ | ✓ | 活动 L1 起始偏移；必须 cluster 对齐 | qcow2.txt L71-L74；qcow2_validate_table L656 |
| 48 | 8 | `refcount_table_offset` | ✓ | ✓ | refcount table 起始偏移；必须 cluster 对齐 | qcow2.txt L76-L79；qcow2.c L1518 |
| 56 | 4 | `refcount_table_clusters` | ✓ | ✓ | refcount table 占用的 cluster 数；QEMU 校验其字节数不超过 8 MiB；非 check 模式不允许为 0 | qcow2.txt L80-L83；qcow2.c L1512-L1524 |
| 60 | 4 | `nb_snapshots` | ✓ | ✓ | 内部快照数；QEMU 上限 65536，快照表总大小上限 64 MiB | qcow2.txt L85-L88；qcow2.h L44、L62 |
| 64 | 8 | `snapshots_offset` | ✓ | ✓ | 快照表起始偏移；有快照时必须 cluster 对齐 | qcow2.txt L90-L93；qcow2.c L1533 |
| 72 | 8 | `incompatible_features` | — | ✓ | 不兼容 feature mask；未知 bit 必须拒绝打开 | qcow2.txt L95-L128 |
| 80 | 8 | `compatible_features` | — | ✓ | 兼容 feature mask；未知 bit 可安全忽略 | qcow2.txt L130-L139 |
| 88 | 8 | `autoclear_features` | — | ✓ | 自动清除 feature mask；写镜像前必须清除未知 bit | qcow2.txt L141-L172 |
| 96 | 4 | `refcount_order` | —（隐式 4） | ✓ | refcount 位宽 = `1 << refcount_order`；规范上限 6（64 bit）；v2 恒为 4（16 bit） | qcow2.txt L174-L179；qcow2.c L1459 |
| 100 | 4 | `header_length` | —（隐式 72） | ✓ | 头部长度（不含扩展）；v3 至少 104 且为 8 的倍数；不能超过 `cluster_size`；QEMU 不检查 8 的倍数，插件校验应强制检查 | qcow2.txt L181-L185；qcow2.c L1365、L1372 |
| 104 | 1 | `compression_type` | — | 条件存在 | 仅当 `header_length > 104` 时存在；0=deflate（QEMU 称 zlib），1=zstd；zstd 需 incompat bit 3 | qcow2.txt L210-L223；qcow2.c L1413 |
| 105 | 7 | padding | — | ✓ | 规范要求 header padding 清零；QEMU 当前写 112 字节 header，故 `compression_type` 后 7 字节为 0 | qcow2.txt L228-L232；qcow2.c L2845 |

> **规范 vs 实现：`size` 对齐。** 规范只说 “Virtual disk size in bytes”，没有直接写出必须是 512 的倍数；QEMU 的 `qcow2_co_create` 要求 `QEMU_IS_ALIGNED(size, BDRV_SECTOR_SIZE)`，而 `qemu-img` 路径在调用前会 `ROUND_UP(create_options->...size, BDRV_SECTOR_SIZE)`，打开时又以 `header.size / 512` 计算 `total_sectors`。本地 QEMU 10.1 实测：请求 1、511、513 字节分别得到 512、512、1024 字节虚拟大小；请求 0 得到 0 字节镜像。  
> — <https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L3404>、<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L3844>、<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L1503>

【建议】第一阶段把虚拟大小定义为：**必须大于 0 且是 512 的整数倍**，不做静默向上取整；非对齐输入直接报参数错误，避免上层对实际容量产生误解。

### 2.2 v3 feature bits 语义与处理策略

【规范】QCOW2 v3 的三个 64-bit mask 定义如下。未知 **incompatible** bit 必须使打开失败；未知 **compatible** bit 可忽略；未知 **autoclear** bit 只能在写入前清除对应 bit 之后才可写。  
— <https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt#L95>

| 类别 | bit | 名称 | 语义 | QEMU 实现行为 | 第一阶段建议 |
| --- | --- | --- | --- | --- | --- |
| incompatible | 0 | Dirty | refcount 可能不一致；访问前应扫描 L1/L2 修复 refcount | 只读打开不做修复；读写打开且非 check 模式时自动调用 `qcow2_co_check_locked`（带 `BDRV_FIX_ERRORS` 与 `BDRV_FIX_LEAKS`）修复 | **拒绝写入/修复**；对 dirty 镜像返回 Unsupported/NeedsRepair，不自动清除 |
| incompatible | 1 | Corrupt | 任何数据结构都可能损坏；除非为了恢复一致性，否则禁止写入 | `BDRV_O_RDWR` 且非 `BDRV_O_CHECK` 时直接 `-EACCES` 拒绝打开 | **一律只读拒绝写入**；不自动修复 |
| incompatible | 2 | External data file | guest 数据在外部数据文件；外部 cluster 不参与 refcount；L2 offset 必须等于 guest offset；不支持压缩簇和内部快照；可与 external data file name 扩展配合 | 需要 `data-file` 选项或扩展；`data_file_raw` 可与 backing 冲突等 | **第一阶段明确不支持**；识别后拒绝 |
| incompatible | 3 | Compression type | 使用非默认压缩（zstd）；`compression_type` 字段必须存在且非 0 | `validate_compression_type` 要求 zstd 必须设置该 bit，zlib 必须清除该 bit；`#ifdef CONFIG_ZSTD` 才支持 zstd | **第一阶段不支持**；压缩功能整体后移 |
| incompatible | 4 | Extended L2 Entries | L2 项使用 128-bit 格式，支持 32 个子 cluster | 要求 `cluster_size >= 16 KiB`；解析、写入、校验均有专门逻辑 | **第一阶段不支持**；保留扩展点 |
| incompatible | 5–63 | 保留 | 必须为 0 | 未知位 → `-ENOTSUP`，优先用 feature name table 给出名称 | **拒绝** |
| compatible | 0 | Lazy refcounts | 可以把 refcount 更新推迟并置 dirty bit | 只允许 v3；`qemu-img` 文档说明主机崩溃后需要重建 refcount（`qemu-img check -r all`） | **第一阶段不支持**；不设置该位；遇到该位按支持能力决定只读或拒绝 |
| compatible | 1–63 | 保留 | 实现可安全忽略未知位 | QEMU 忽略 | 只读探测可忽略；写入时必须保留原值，第一方新镜像不设置 |
| autoclear | 0 | Bitmaps | 表示 bitmaps 扩展数据一致 | 与 bitmaps extension 配对；bit 清除时 QEMU 将已有 bitmaps 视为不一致并告警/丢弃扩展 | **第一阶段不支持**；遇到 extension/bit 组合按校验规则拒绝或告警只读 |
| autoclear | 1 | Raw external data | 外部数据文件可独立作为 raw 镜像读取；写入零必须同步外部文件；与 backing 冲突；仅当 incompat bit 2 设置时允许 | 配合 `data_file_raw` 选项，创建时还要求 metadata preallocation | **第一阶段不支持** |
| autoclear | 2–63 | 保留 | 写前必须清除未知 bit | QEMU 在可写且非 inactive 打开时清除未知 autoclear 位并写回 header | 只读可忽略；写路径必须先拒绝或显式清除并记录 |

原文与源码位置：

- Dirty/Corrupt/External data/Compression type/Extended L2：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt#L96>
- Dirty 自动修复：QEMU 5.2 `block/qcow2.c` L1810-L1827，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L1810>
- Corrupt 拒绝读写：`block/qcow2.c` L1436-L1444，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L1436>
- 未知 incompat 拒绝：`block/qcow2.c` L1424-L1434，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L1424>
- 压缩类型校验：`validate_compression_type`，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L1256>
- 未知 autoclear 清除：`block/qcow2.c` L1722-L1727，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L1722>

### 2.3 Header extensions

【规范】紧接 header 之后是可选扩展区，直到 `backing_file_offset`（如果有 backing）或第一个 cluster 末尾（没有 backing）。每个扩展由 4 字节 type、4 字节 length、length 字节 data、以及向上取整到 8 字节的 padding 组成；`type=0` 表示扩展区结束。除非特别说明，同一 type 在同一个镜像中最多出现一次。未知扩展可安全忽略，但实现若重写 header 必须保留它。  
— <https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt#L234>

| Type（十六进制） | 名称 | 数据布局/长度 | 规范要求与 QEMU 实现 | 第一阶段建议 |
| --- | --- | --- | --- | --- |
| `0x00000000` | End of header extension area | 无数据（len=0） | 终止扩展扫描；QEMU `qcow2_read_extensions` 遇到即返回 | 生成镜像时写显式 END；解析时允许其后为 0 |
| `0xe2792aca` | Backing file format name string | 字符串，无 NUL；长度 = 字节数 | 与 backing 名配合；QEMU 检查长度 `< sizeof(bs->backing_format)`；v2/v3 都可有（实测 v2 backing 也可带该扩展） | 第一阶段不生成；校验时可解析但拒绝实际 backing |
| `0x6803f857` | Feature name table | N 个 48 字节条目：type(1)、bit(1)、name(46) | 仅用于向不支持某 feature 的工具显示可读名称；QEMU 在 v3 且 cluster > 4 KiB 时写入 8 个条目（384 B）；≤4 KiB cluster 时省略以给 backing 名留空间 | 可选；第一阶段新镜像**不写**，解析时跳过/保留；不要依赖它做能力判断 |
| `0x23852875` | Bitmaps extension | 24 字节：`nb_bitmaps(u32)`、`reserved(u32)`、`directory_size(u64)`、`directory_offset(u64)` | `nb_bitmaps>=1` 且 QEMU 上限 65535；reserved 必须 0；directory offset 必须 cluster 对齐；directory size 上限 64 MiB（1024×65535） | 第一阶段不支持；识别后拒绝 |
| `0x0537be77` | Full disk encryption header pointer | 16 字节：`offset(u64)`、`length(u64)` | 仅当 `crypt_method=2`（LUKS）时必须存在、其他方法必须不存在；offset cluster 对齐；QEMU 检查长度精确为 16，offset 对齐；header 实际占用可向上取整 cluster | 第一阶段不支持；识别后拒绝 |
| `0x44415441` | External data file name string | 字符串，无 NUL；长度 = 字节数 | 仅在 incompat bit 2 设置时可有；QEMU 读入为 `image_data_file` | 第一阶段不支持 |
| 其他 | Unknown header extension | 任意长度数据 | 规范允许安全忽略；QEMU 保存到 `unknown_header_ext` 并在重写 header 时写回；`ext.len > end_offset - offset` 时拒绝，防止越界 | 只读探测可保留/告警；若未来写路径不能逐字节保留则拒绝写入 |

原文与源码位置：

- 扩展布局、type 表、最多一次、未知扩展：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt#L234>
- Feature name table：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt#L280>
- QEMU 扩展解析与长度边界检查：`qcow2_read_extensions`，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L195>（长度检查见 L230-L243）
- QEMU 只对 v3 且 cluster_size > 4096 写 feature name table 的注释：`block/qcow2.c` L2921-L2927，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L2921>
- QEMU 写 END 标记和 backing 文件名：`qcow2_update_header`，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L3012>、<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L3021>

【实现】header 重写只能在第一个 cluster 内完成；QEMU 源码注释明确说明：

> “qcow2 was not designed to allow such changes, so if we run out of space (we can only use the first cluster) this function may fail.”  
> — `block/qcow2.c` L2786-L2788，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L2786>

这直接影响插件设计：如果以后要修改 backing 文件名、feature table 或增加扩展，必须把“第一 cluster 剩余空间”纳入布局规划，并保证未知扩展/未知 header 字段可原样保留。

### 2.4 本地 QEMU 10.1 实测的 header 事实（非规范）

以下为 2026-12-27 在临时目录用 `qemu-img create` 生成后手工解析的结果，用于说明【实现】默认值：

| 样本 | 创建参数 | 实测 header 关键值 | 文件逻辑大小 |
| --- | --- | --- | --- |
| v3 默认 | `qemu-img create -f qcow2 x.qcow2 1M` | version=3，`cluster_bits=16`，`refcount_order=4`，`header_length=112`，`compression_type=0`，三个 feature mask 全 0，feature name table 384 B；L1 在 `0x30000`，refcount table 在 `0x10000`，refcount block 在 `0x20000` | 197120 B（不是 4×64 KiB；QEMU 最后部分截短） |
| v2 默认 | `qemu-img create -f qcow2 -o compat=0.10 x.qcow2 1M` | version=2，无 v3 字段，无 feature name table；L1/refcount table/refcount block 布局同上 | 197120 B |
| v3 + backing | `-b base.raw -F raw` | `backing_file_offset=0x210`（528），`backing_file_size=8`，先写 backing format 扩展、feature name table、END，再写 backing 名 | 197120 B |
| v2 + backing | `-o compat=0.10 -b base.raw -F raw` | header=72 B，后面紧跟 backing format 扩展，backing 名位于 `0x60` | 197120 B |
| v3 + extL2 | `-o extended_l2=on,cluster_size=16k` | `cluster_bits=14`，`incompatible_features=0x10`，`header_length=112` | 49664 B |
| v3 + lazy_refcounts | `-o lazy_refcounts=on` | `compatible_features=0x1`，无 dirty bit | 197120 B |

对应实现行为：QEMU 5.2 `qcow2_update_header` 写 v3 时使用 `sizeof(*header)`（112 字节），v2 只写前 72 字节；`header_length` 为 112 的原因包括 `compression_type` 和 7 字节 padding。源码：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L2820>、<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L2856>。

---

## 3. Cluster、L1/L2、refcount 与容量边界

### 3.1 Cluster 几何与 L1/L2 寻址

【规范】设 `C = 1 << cluster_bits`，`refcount_bits = 1 << refcount_order`。

- 普通 L2 项 8 字节：`l2_entries = C / 8 = 2^(cluster_bits - 3)`；单个 L2 表覆盖的 guest 空间为 `C * l2_entries = C² / 8`。
- Extended L2 项 16 字节：`l2_entries = C / 16 = 2^(cluster_bits - 4)`；单个 L2 表覆盖 `C² / 16`。
- guest 偏移到 L1/L2 索引：

```text
l2_index = (guest_offset / C) % l2_entries
l1_index = (guest_offset / C) / l2_entries
```

- L1/L2 寻址公式原文：QEMU 5.2 `docs/interop/qcow2.txt` L505-L520，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt#L505>。
- QEMU 内部实现用移位/掩码：`offset_to_l1_index`、`offset_to_l2_index`、`size_to_l1`，见 `block/qcow2.h` L677-L691，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.h#L677>。

**L1 表项（64 bit，大端）**

| 位 | 语义 | 约束 |
| --- | --- | --- |
| 0–8 | 保留 | 必须为 0 |
| 9–55 | L2 table 的 host 字节偏移中的位 9–55 | 必须 cluster 对齐；为 0 表示该 L1 项及其描述的所有 cluster 未分配 |
| 56–62 | 保留 | 必须为 0 |
| 63 | COPIED | 仅活动 L1 表中准确：1 表示该 L2 table 的 refcount 恰好为 1；0 表示未使用或需要 COW |

依据：qcow2.txt L522-L539，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt#L522>；QEMU mask：`L1E_OFFSET_MASK 0x00fffffffffffe00`、`L1E_RESERVED_MASK 0x7f000000000001ff`（master `block/qcow2.h` L595、L596，<https://gitlab.com/qemu-project/qemu/-/blob/master/block/qcow2.h#L595>）。

**普通 L2 表项（64 bit）**

| 位 | 语义 | 约束 |
| --- | --- | --- |
| 0 | ZERO（标准 cluster descriptor） | 1 表示该 guest cluster 读取为全零；v2 和 ext L2 中此位必须为 0；ext L2 用子 cluster bitmap 表达零 |
| 1–8 | 保留 | 必须为 0 |
| 9–55 | host cluster 偏移（标准 descriptor） / 压缩数据偏移与扇区数（压缩 descriptor） | 普通/零分配时 cluster 对齐且 offset < 2^56；压缩时按压缩格式解码 |
| 56–61 | 保留 | 必须为 0 |
| 62 | COMPRESSED | 1=压缩 cluster；0=标准 cluster |
| 63 | COPIED | 仅活动表准确；标准 cluster refcount 恰为 1 时为 1；压缩 cluster 必须为 0 |

依据：qcow2.txt L541-L592，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt#L541>；QEMU 5.2 解码逻辑 `qcow2_get_cluster_type`，`block/qcow2.h` L708-L732，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.h#L708>。

**标准 cluster descriptor 的四种语义**（不含 ext L2；v3）：

| 条件 | 类型 | 读取结果 | 是否占用/计入 refcount |
| --- | --- | --- | --- |
| bit0=0，offset=0，bit63=0 | Unallocated / sparse | 有 backing 则读 backing；无 backing 或超出 backing 大小则读 0 | 否 |
| bit0=1，offset=0 | Zero-plain | 恒读 0，**不读 backing** | 否 |
| bit0=1，offset≠0 | Zero-allocated（预分配零） | 恒读 0，host cluster 仍被保留 | 是，offset 指向已分配 cluster |
| bit0=0，offset≠0 | Normal | 读 host cluster 中数据 | 是 |
| bit62=1 | Compressed | 按压缩描述符读取并解压为整个 guest cluster | 按压缩数据占用的 512 字节扇区范围计 refcount；COPIED 必须 0 |

原文：“If a cluster is unallocated, read requests shall read the data from the backing file (except if bit 0 in the Standard Cluster Descriptor is set). If there is no backing file or the backing file is smaller than the image, they shall read zeros for all parts that are not covered by the backing file.” — qcow2.txt L594-L598，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt#L594>。

> **【实现】external data file 的歧义消解**：当存在 external data file 时，host cluster offset 0 是合法数据偏移；QEMU 在 offset=0 时依赖 bit63（COPIED=1 视为 NORMAL，否则 UNALLOCATED）区分。`qcow2_get_cluster_type` 源码注释：“Offset 0 generally means unallocated, but it is ambiguous with external data files because 0 is a valid offset there. However, all clusters in external data files always have refcount 1, so we can rely on QCOW_OFLAG_COPIED to disambiguate.” — `block/qcow2.h` L720-L730，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.h#L720>。第一阶段不支持 external data file，因此 offset=0 且 bit63=1 的标准项可直接判为非法。

**压缩 cluster descriptor**：`x = 62 - (cluster_bits - 8)`；位 0..x-1 为 host 偏移（通常既不 cluster 对齐也不扇区对齐），位 x..61 为压缩数据相对于“包含 offset 的首个 512 字节扇区”额外占用的扇区数；实际读取扇区数 = 字段值 + 1；位 62=1、位 63=0。规范还规定：若 `cluster_bits` 小到该偏移字段包含 55 位以上的位，这些高位必须为 0；末尾扇区可以同时被下一个压缩 cluster 的尾部共享。— qcow2.txt L575-L592，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt#L575>。QEMU 读取时计算 `csize = nb_csectors * 512 - (coffset & 511)`：`block/qcow2.c` L4634-L4670，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L4634>。

### 3.2 Refcount table / block / 引用计数

【规范】QCOW2 用两级结构为每个 host cluster 保存 refcount：第一级为 refcount table（可变大小，连续存储，占 `refcount_table_clusters` 个 cluster），第二级为 refcount blocks（每个恰好一个 cluster）。在任意偏移处查询 refcount 的公式：

```text
refcount_block_entries = (cluster_size * 8 / refcount_bits)
refcount_block_index   = (offset / cluster_size) % refcount_block_entries
refcount_table_index   = (offset / cluster_size) / refcount_block_entries
refcount_block         = refcount_table[refcount_table_index]
return refcount_block[refcount_block_index]
```

原文与图示：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt#L430>。

**Refcount table 项（64 bit）**

| 位 | 语义 |
| --- | --- |
| 0–8 | 保留，必须为 0 |
| 9–63 | refcount block 的 host 偏移（cluster 对齐）；若为 0，则该 refcount block 尚未分配，其管理的所有 cluster refcount 均为 0 |

**Refcount block 项**：宽度 `refcount_bits`；值为 0 表示空闲，1 表示占用且独占，`>= 2` 表示被多个引用共享，任何写入必须 COW。原文：

> “A refcount of 0 means that the cluster is free, 1 means that it is used, and >= 2 means that it is used and any write access must perform a COW (copy on write) operation.”  
> — qcow2.txt L433-L436，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt#L433>

- refcount 条目宽度是 1、2、4、8、16、32、64 bit（`refcount_order` 0–6）；小于 1 字节时，bit 0 是该条目在字节内的最低有效位。— qcow2.txt L474-L480，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt#L474>
- v2 固定 16 bit；v3 的 QEMU 创建选项接受 1..64 的 2 的幂（本地实测 `refcount_bits=1,2,4,8,16,32,64` 均能创建），但**所有** v3 镜像必须把 `refcount_order` 写成对应值；QEMU 打开时仅检查 `> 6`。— `block/qcow2.c` L1459-L1467，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L1459>；`block/qcow2.c` L3344-L3360，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L3344>
- 元数据自身也必须被 refcount 覆盖，包括：header 所在 cluster、L1 表、refcount table、所有 refcount block、L2 表、数据 cluster、快照表与快照 L1、bitmap 目录/表/数据等。QEMU 初始创建时先分配 header/refcount table/refcount block 三个 cluster，再通过 `qcow2_alloc_clusters(bs, 3 * cluster_size)` 为其建立 refcount。— `block/qcow2.c` L3604-L3670，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L3604>
- refcount 增加时必须检测上限溢出；QEMU 在检查中使用 `refcount == refcount_max` 报告 corruption 并提示用 `qemu-img amend` 增加宽度或 convert 重建。— `block/qcow2-refcount.c` L1548-L1558，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2-refcount.c#L1548>
- COPIED 位只是优化/提示，不是权威数据：规范明确它仅在活动 L1/活动 L2 中准确，加载内部快照时必须根据 refcount 重建 bit 63。— qcow2.txt L534-L539、L661-L664，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt#L534>、<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt#L661>

### 3.3 容量上限、QEMU 实现上限与 64 位溢出

#### 3.3.1 虚拟容量（QEMU 32 MiB L1 表上限）

规范本身只限制 `l1_size` 为 u32；QEMU 实现限制 L1 表最大 **32 MiB**，即最多 `32 MiB / 8 = 4,194,304` 个 L1 项。结合不同 cluster 大小，QEMU 能覆盖的最大虚拟大小如下（普通 L2 与 ext L2 分别列出；二进制单位）：

| cluster 大小 | 普通 L2 表项数 | 普通 L2 覆盖 | 32 MiB L1 最大虚拟大小 | ext L2 表项数 | ext L2 覆盖 | ext L2 最大虚拟大小 |
| --- | --- | --- | --- | --- | --- | --- |
| 512 B | 64 | 32 KiB | **128 GiB**（2^37） | 不支持（<16 KiB） | — | — |
| 4 KiB | 512 | 2 MiB | **8 TiB**（2^43） | 不支持 | — | — |
| 16 KiB | 2,048 | 32 MiB | **128 TiB**（2^47） | 1,024 | 16 MiB | **64 TiB**（2^46） |
| 64 KiB | 8,192 | 512 MiB | **2 PiB**（2^51） | 4,096 | 256 MiB | **1 PiB**（2^50） |
| 2 MiB | 262,144 | 512 GiB | **2 EiB**（2^61） | 131,072 | 256 GiB | **1 EiB**（2^60） |

公式（与上表一致）：

- 普通 L2：`max_virtual = (32 MiB / 8) * (C * C / 8) = C² × 2^19` 字节。
- ext L2：`max_virtual = (32 MiB / 8) * (C * C / 16) = C² × 2^18` 字节。
- 均要求 `max_virtual <= INT64_MAX`（上述最大 2 EiB = 2^61，安全）。

来源与原文：

- 规范注释：“qemu has an implementation limit of 32 MB as the maximum L1 table size. With a 2 MB cluster size, it is unable to populate a virtual cluster beyond 2 EB (61 bits); with a 512 byte cluster size, it is unable to populate a virtual size larger than 128 GB (37 bits). Meanwhile, L1/L2 table layouts limit an image to no more than 64 PB (56 bits) of populated clusters...” — <https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt#L51>
- QEMU 常量 `QCOW_MAX_L1_SIZE (32 * MiB)`：`block/qcow2.h` L58，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.h#L58>。
- 规范对 2M cluster 压缩偏移的说明：“+2M cluster size requires compressed clusters to reside below 512 TB (49 bits)” — <https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt#L499>。

#### 3.3.2 Host 偏移与压缩偏移的 56-bit 边界

| 项目 | 位宽/上限 | 说明 |
| --- | --- | --- |
| L1/L2 普通 host cluster 偏移 | 位 9–55，共 47 位 → 字节偏移 < **2^56 = 64 PiB** | `QCOW_MAX_CLUSTER_OFFSET = (1ULL << 56) - 1`；元数据（L1/L2 table、数据 cluster）都必须指向 64 PiB 以下（QEMU 文档原文使用 “64 PB (56 bits)”，按二进制即 64 PiB） |
| 压缩 cluster host 偏移 | 有效位数 = `min(62 - (cluster_bits - 8), 56)` | 因为压缩偏移字段自身 `x = 62-(cb-8)` 位，且规范要求超出 bit 55 的高位为 0。故：512 B–16 KiB cluster 为 56 位（64 PiB）；32 KiB 为 55 位（32 PiB）；64 KiB 为 54 位（16 PiB）；2 MiB 为 49 位（512 TiB） |
| refcount table 项 | 位 9–63 → 理论上 64-bit 空间 | 但实际受 QEMU 的 signed int64 API、文件长度和 refcount table 大小上限约束；规范提醒“refcount table 可以覆盖到 64 PB 以后，但 L1/L2 等元数据仍必须指向 64 PB 之前” |
| 文件/表偏移计算 | 有符号 `INT64_MAX` | QEMU `qcow2_validate_table` 明确以 signed INT64_MAX 为上限，因为后续值会传给接收 `int64_t` 的函数 |

来源：

- 56-bit 普通 cluster 偏移与 2M 压缩偏移：qcow2.txt L499-L503，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt#L499>。
- 压缩描述符高位清零：qcow2.txt L575-L585，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt#L575>。
- `QCOW_MAX_CLUSTER_OFFSET` 与注释：`block/qcow2.h` L46-L50，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.h#L46>。
- QEMU `qcow2_validate_table` 的 signed INT64_MAX 检查：`block/qcow2.c` L656-L675，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L656>。
- refcount table 可覆盖更大空间但元数据受限的原文：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt#L446>。

#### 3.3.3 QEMU 的其它实现上限（用于兼容与 DoS 防护）

| 限制 | 值 | 来源 |
| --- | --- | --- |
| 最大 cluster size | 2 MiB（`cluster_bits <= 21`） | qcow2.txt L41；`block/qcow2.h` L108-L109 |
| ext L2 最小 cluster | 16 KiB（`cluster_bits >= 14`） | qcow2.txt L45；`block/qcow2.c` L3298 |
| 最大 L1 表 | 32 MiB | `block/qcow2.h` L58；qcow2.txt L51 |
| 最大 refcount table | 8 MiB | `block/qcow2.h` L54；qcow2.txt L451 |
| 最大内部快照数 | 65,536 | `block/qcow2.h` L44 |
| 最大快照表总大小 | 64 MiB（1024 × 65536） | `block/qcow2.h` L62 |
| 每个快照 extra data | 1,024 字节 | `block/qcow2.h` L65；`block/qcow2-snapshot.c` L129 |
| 最大 bitmap 数 | 65,535（QEMU 支持） | `block/qcow2.h` L68；qcow2.txt L309 |
| bitmap directory 最大 | 64 MiB（1024 × 65535） | `block/qcow2.h` L69 |
| bitmap granularity | QEMU 仅支持 9–31（规范写 0–63） | qcow2.txt L793-L803；`block/qcow2-bitmap.c` L41-L42 |
| bitmap name 最大 | 1,023 字节 | `block/qcow2-bitmap.c` L43 |
| backing 文件名最大 | 1,023 字节 | qcow2.txt L32；`block/qcow2.c` L1688 |

**Refcount 覆盖瓶颈示例（【规范】+【实现】）**：QEMU 最大 refcount table 为 8 MiB，即最多 1,048,576 个 refcount table 项。每项指向 1 个 refcount block，每个 block 可覆盖 `C * 8 / refcount_bits` 个 cluster。

- 最坏情况：`cluster_size=512` 且 `refcount_order=6`（64-bit refcount），每 block 覆盖 `512*8/64 = 64` 个 cluster（32 KiB）；总计最多覆盖 `1,048,576 × 32 KiB = 32 GiB`（2^35）。规范原文亦举此例：“in the worst case, with a 512 cluster size and refcount_order of 6, it is unable to access beyond 32 GB (35 bits).” — <https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt#L451>
- 2 MiB cluster + 16-bit refcount：每 block 覆盖 `2 MiB * 8 / 16 = 1,048,576` 个 cluster（每个 2 MiB），即 2 TiB；1,048,576 个 table 项 → 2 EiB。与上文 32 MiB L1 的最大虚拟大小一致。

#### 3.3.4 64 位溢出检查清单（插件必须使用 checked arithmetic）

1. `l1_size * 8`、`refcount_table_clusters * cluster_size`、`entries * entry_len` 先做除法上限检查或 128 位检查，禁止 `u32 * size_t` 回绕。
2. `offset + length` 不得超过 `INT64_MAX`、实际文件长度（允许 QEMU 兼容的“最后一个半分配 cluster”例外时必须单独建模，不能把越界读变成未初始化内存）。
3. `size_to_l1(size)` 的向上取整不能用 `(size + (1<<shift) - 1) >> shift` 直接对 `UINT64_MAX` 附近的 `size` 计算，应改用除法/余数或更宽整数；`header.size` 是 u64，但 QEMU 块层实际以 int64 传递偏移。
4. `cluster_index = offset >> cluster_bits`、`refcount_table_index = cluster_index >> refcount_block_bits` 的移位量必须 < 64；`cluster_bits` 先限制到 9..21，`l2_bits`、`refcount_block_bits` 随之受限。
5. refcount 自增前检查 `refcount == refcount_max`（否则溢出回绕成 0，导致已用 cluster 被当成空闲）。
6. 压缩 cluster 的 `nb_csectors * 512`、`coffset + csize` 必须用宽整数/checked 运算，并验证不超过文件长度；解压输出必须以 `cluster_size` 为硬上限。
7. 虚拟容量检查用“除法覆盖”判定：`l1_size >= ceil(size / (C * l2_entries))`，不要把 `l1_size * C * l2_entries` 先乘出来再比较。

QEMU 的 `qcow2_validate_table` 给出的检查模式可直接借鉴：

> “if (entries > max_size_bytes / entry_len) ...; /* Use signed INT64_MAX as the maximum even for uint64_t header fields, because values will be passed to qemu functions taking int64_t. */ if ((INT64_MAX - entries * entry_len < offset) || (offset_into_cluster(s, offset) != 0)) ...”  
> — `block/qcow2.c` L656-L675，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L656>

### 3.4 Sector / cluster 约束汇总

- **【规范】** `cluster_bits >= 9`，即 cluster 至少 512 字节；总为大端；L1/L2/refcount table/snapshots/bitmap directory 等结构起始 cluster 对齐；L2 表和 refcount block 各恰好 1 个 cluster；backing 文件名必须位于第一个 cluster 内且 `<= 1023` 字节。
- **【实现】** QEMU 允许 512 B、1 KiB、2 KiB、4 KiB、8 KiB、16 KiB、32 KiB、64 KiB、128 KiB、256 KiB、512 KiB、1 MiB、2 MiB 共 13 档 2 的幂（即 `cluster_bits` 9..21）；不是 2 的幂、超过 2 MiB、小于 512 B 均拒绝（`validate_cluster_size`，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L3286>）。
- **【实现】** QEMU 创建和截断要求虚拟大小为 512 的倍数；`qemu-img create` 会在调用 core create 前静默 `ROUND_UP`；打开时 `total_sectors = header.size / 512`。QEMU 的数据读写路径按 512 字节扇区/块层对齐；qemu-img 的 `map`、`compare`、`convert` 等也按扇区粒度处理。
- **【实现】** QEMU 的 `qemu-img create` 允许 0 字节虚拟大小（实测生成 0 字节 `size`），但 0 大小的磁盘对常规 VM 没有意义；第一阶段建议拒绝 0。
- **【建议】** 第一阶段只接受：2 的幂、512 B..2 MiB、默认 64 KiB、`virtual_size > 0` 且 `virtual_size % 512 == 0`、`l1_size` / `refcount_table` 不超过 QEMU 上限、所有 host cluster 偏移在 2^56 以下。`extended_l2`、`refcount_bits != 16`、`cluster_size` 对应的超大 metadata 组合（由上限公式拒绝）不在第一阶段。

### 3.5 第一方 mkfs 的空白镜像初始布局建议

【规范】没有规定固定的 cluster 排列；只要求各结构对齐、不重叠、引用正确且 refcount 自洽。QEMU 的初始布局（本地实测）是：cluster 0 = header；cluster 1 = refcount table；cluster 2 = refcount block；cluster 3 起 = L1 表；文件逻辑长度在最后一个所需表项处截短。QEMU 创建完最小 header 后打开镜像、分配 header/refcount table/refcount block 三个 cluster，再 `blk_truncate` 到请求大小（必要时扩展 L1）。源码：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L3560>、<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L3645>。

【建议】第一方 mkfs 采用更规整、便于自校验的空白布局（不是 QEMU 的逐字节布局，但应通过 QEMU 检查）：

1. 计算 `l1_size = ceil(virtual_size / (C * l2_entries))`（普通 L2，`l2_entries = C/8`）；校验 `l1_size*8 <= 32 MiB`。
2. 计算 `l1_clusters = ceil(l1_size * 8 / C)`。
3. 固定使用 16-bit refcount（`refcount_order=4`）。`E = C * 8 / 16 = C/2` 个 cluster/refcount block；`P = C / 8` 个 refcount table 项/cluster。
4. 求最小自洽固定点：`N = 1 + T + B + l1_clusters`，其中 `B = ceil(N / E)`，`T = ceil(B / P)`；反复迭代直至不再增长。校验 `T * C <= 8 MiB`。
5. 布局：cluster 0 = header（v3 112 B header + 显式 END 扩展 + 其余清零；v2 72 B header + 显式 END + 清零）；clusters `1..T` = refcount table；clusters `1+T..T+B` = refcount blocks；其余至 `N-1` = L1 表（全 0）；文件逻辑长度 = `N * C`（末尾可全部为 0）。
6. 所有 cluster `0..N-1` 的 refcount = 1；其余为 0。refcount table 的 `B` 个非零项依次指向各 refcount block；所有 L1 项为 0（表示所有 guest cluster 未分配）；当被读取时，无 backing 的未分配 cluster 返回全 0。
7. 不设置 backing、snapshot、bitmap、dirty/corrupt、lazy、extL2、external data、compression 或 encryption；v3 的 `incompatible_features = compatible_features = autoclear_features = 0`，`crypt_method = 0`，`compression_type = 0`，`refcount_order = 4`，`header_length = 112`（v2 无这些字段）。
8. 生成时先写数据/元数据、最后写 header；使用临时文件 + 落盘 + 原子 rename（同目录）发布，拒绝无显式确认地覆盖已有文件。此条是【建议】的工程安全措施，不是 QCOW2 规范要求。

该布局中 refcount table 和 refcount blocks 都覆盖自身，且所有元数据从 cluster 0 连续排列，refcount block 0 的前 `N mod E` 个条目为 1；若需要多块 refcount block，后续各块对应区间同理。具体实现时应通过独立的只读校验器（第 6 节）与 QEMU `qemu-img check` 双重验证自洽性。

---

## 4. 各项功能语义与兼容性

本节先说明每项功能的格式语义、QEMU 行为和兼容性，再在 4.12 给出第一阶段取舍；第 8 节做汇总。

### 4.1 Backing file 链、外部快照与 COW

**格式存储**

- 【规范】如果没有 backing，`backing_file_offset=0`。如果有 backing，文件名存放在第一个 cluster 中、扩展区之后、`backing_file_offset` 指向的位置；**不保证 NUL 结尾**；长度 `backing_file_size <= 1023`。— qcow2.txt L23-L34、L260-L266，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt#L23>。
- 【规范】backing 文件名可用 `0xe2792aca` 扩展声明 backing format 字符串；QEMU 同时支持该扩展。— qcow2.txt L238-L246；QEMU `qcow2_read_extensions` L250-L266，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L250>。
- 【实现】QEMU 读取 backing 名时检查：`len > MIN(1023, cluster_size - backing_file_offset) || len >= sizeof(bs->backing_file)` 则报错；backing 名按字节读取并补 NUL 终止用于内部字符串。— `block/qcow2.c` L1686-L1703，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L1686>。

**路径解析与安全（【实现】）**

- QEMU 允许 backing 为**相对路径、绝对路径或带 protocol 的字符串**（如 `http:`、`nbd:` 等）；相对路径以当前镜像文件所在目录为基准解析。源码注释：“backing_file can either be relative, or absolute, or a protocol. If it is relative, it must be relative to the chain.” — `block.c` L5642-L5645，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block.c#L5642>。
- `bdrv_get_full_backing_filename_from_filename`：若 `path_has_protocol(backing) || path_is_absolute(backing)` 直接原样返回；否则调用 `path_combine(backed, backing)`。— `block.c` L318-L333，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block.c#L318>。
- `qemu-img` 文档：“If a relative path name is given, the backing file is looked up relative to the directory containing FILENAME.” 以及 “Note that a given backing file will be opened to check that it is valid. Use `-u` option to enable unsafe backing file mode, which means that the image will be created even if the associated backing file cannot be opened.” — <https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/tools/qemu-img.rst#L443>、<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/tools/qemu-img.rst#L468>。
- QEMU 打开 backing 时以只读方式打开：`/* backing files always opened read-only */`，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block.c#L6228>。

> **安全结论**：规范只把 backing 名当作一个最长 1023 字节的非 NUL 字符串，不定义路径沙箱、编码或协议限制；QEMU 的实现允许绝对路径、`..` 路径遍历和 protocol URL。对不可信镜像自动跟随 backing 会产生任意宿主文件读取/网络访问/信息泄露风险，也容易造成链环或 TOCTOU。这是插件必须自行设计的**策略边界**，不能照搬 QEMU 的宽松解析。

**读取与 COW 语义**

- 未分配 guest cluster：有 backing 则读 backing，没有 backing 或 backing 小于当前镜像大小则读 0（规范原文见 3.1）。
- 写入时：若 cluster 未分配、是 zero plain、是 compressed，或 refcount > 1（L2 COPIED 位为 0 的已分配 cluster），必须分配新 cluster 并 COW，不能原地写。QEMU `cluster_needs_new_alloc()` 的注释与逻辑：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2-cluster.c#L1309>。
- 部分 cluster 写入时，需要保留未写入区域的旧内容：QEMU `calculate_l2_meta()` 计算 `cow_start`/`cow_end`，`perform_cow()` 从原 cluster/backing 读取这些区域，连同新数据写入新 cluster，然后再更新 L2 并递减旧 cluster refcount；源码 <https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2-cluster.c#L874>、<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2-cluster.c#L1135>。
- 外部快照：QEMU 文档把外部快照实现为 backing chain 上的 overlay；`[A] <-- [B]`，箭头表示 A 是 B 的 backing file，B 是 active layer。每个 overlay 只保存相对 backing 的 delta，不包含完整时间点数据。— `docs/interop/live-block-operations.rst` L32-L68，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/live-block-operations.rst#L32>；原文 “Rather, think of files as a delta from the backing file” L228，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/live-block-operations.rst#L228>。
- `block-stream`（把 backing 数据合并进 overlay）、`block-commit`（把 overlay 合并进 backing）、`blockdev-mirror`/`blockdev-backup` 属于 QEMU block layer 的 job，不是 QCOW2 磁盘格式中的结构；`qemu-img rebase` 只改 backing 关系，safe 模式会合并差异，unsafe 模式只改指针。— 同上；`qemu-img.rst` L658-L694，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/tools/qemu-img.rst#L658>。

**兼容性**

- backing 与 raw external data（autoclear bit 1）不兼容（规范 L28-L29；qcow2.txt L160-L168）；v2/v3 都支持 backing。
- 旧 QEMU/第三方工具可能不支持 backing format 扩展，或默认按文件内容探测格式；不写 `-F` 可能导致误判。QEMU 从扩展读取 `bs->backing_format` 并用于打开 backing，源码 L250-L266 与 L6233-L6235。
- 相对路径在镜像移动/重命名后会失效；绝对路径在迁移后失效或指向错误文件。QEMU 的 unsafe rebase 仅用于修复路径，不校验内容。

**第一阶段建议**：**不创建、不读取、不跟随 backing**。`backing_file_offset != 0` 的镜像在探测阶段标记为 `UnsupportedFeature("backing-file")`，不解析路径、不打开 backing 文件；创建 API 拒绝 `backing_file` 参数。第二阶段引入独立 `BackingPolicy` 后再支持（见第 6.3 节）。

### 4.2 Zero cluster、discard 与 “compact”

**Zero cluster**

- v3 才能使用标准 L2 bit 0 的 zero 语义；v2 中该位必须为 0。QEMU 在读取路径中若在 v2 镜像发现 ZERO_PLAIN/ZERO_ALLOC，会直接报 corruption：`if (s->qcow_version < 3 && (type == ...ZERO...)) qcow2_signal_corruption(...)`，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2-cluster.c#L643>。
- Zero-plain（bit0=1、offset=0）不占 host cluster、不计 refcount、忽略 backing，读取恒为 0；Zero-alloc（bit0=1、offset≠0）占 host cluster、计 refcount、读取仍恒为 0。规范把两种合在 “Standard Cluster Descriptor bit 0” 中，并说明：“The host cluster offset can be used to describe a preallocation, but it won't be used for reading data from this cluster, nor is data read from the backing file if the cluster is unallocated. With version 2 or with extended L2 entries (see the next section), this is always 0.” — <https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt#L553>。
- 写零：QEMU v3 可以把 cluster 标记为 zero 并可选 unmap 释放旧 cluster；v2 且没有 backing 时退化为 discard（变成 unallocated，因无 backing 仍读 0）；v2 且有 backing 时返回 `-ENOTSUP`，因为直接 unallocated 会暴露 backing 的旧数据。源码 `qcow2_co_pwrite_zeroes` 与 `qcow2_subcluster_zeroize`：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L3893>、<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2-cluster.c#L2110>。

**Discard**

- QEMU 的 guest discard（`qcow2_co_pdiscard`）只处理整 cluster 对齐区域；对最后一个不完整尾 cluster 有特例；否则 `-ENOTSUP`。对 v2 + backing 返回 `-ENOTSUP`，注释原文：

  > “If the image does not support QCOW_OFLAG_ZERO then discarding clusters could expose stale data from the backing file.”  
  > — `block/qcow2.c` L3954-L3957，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L3954>

- 对 v3/无 backing 的情况，discard 会把 L2 项变为 0 或 zero 标记并递减/释放 cluster refcount；是否真正释放宿主文件空间取决于下层协议是否支持 discard/hole punch（QEMU 的 `discard_passthrough`、`pass-discard-*` 选项决定是否向下传递 discard，见 `block/qcow2.c` L710-L730）。
- Discard 不是数据安全擦除：即使 host 层 punch hole，底层存储/缓存/快照仍可能有残留；需要安全擦除应使用专门工具，不能把 guest `discard`/`blkdiscard` 当成安全抹除。

**Compact（紧凑化/瘦身）**

QCOW2 格式本身**没有**单独的 “compact” 标志、命令或 on-disk 结构。所谓 compact 是运维操作目标，常见手段属于工具链/社区惯例：

1. **离线重写**：`qemu-img convert -O qcow2 src.qcow2 dst.qcow2`，`qemu-img` 文档说明转换 “is also useful to get smaller image when using a growable format ... empty sectors are detected and suppressed from the destination image”，并可用 `-c` 输出压缩镜像（压缩是只读语义：被重写的压缩 sector 会变回未压缩数据）。— <https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/tools/qemu-img.rst#L419>
2. **文件系统感知的 sparsify**：`virt-sparsify` 可以在 VM 关机时将 guest 文件系统空闲空间归零/打洞，输出 qcow2 更紧凑；`--compress` 仅对 qcow2 输出有效，`--in-place` 依赖 discard/unmap。— <https://libguestfs.org/virt-sparsify.1.html>
3. **运行时回收**：guest 文件系统 `fstrim` / `discard` 触发 qcow2 释放 cluster；`qemu-nbd --discard=unmap` 等把 discard 传到 host（QEMU `qemu-nbd` 文档说明 `--discard` 默认 `ignore`）。— <https://www.qemu.org/docs/master/tools/qemu-nbd.html>、<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/tools/qemu-img.rst#L424>

【建议】第一阶段不做 discard/zero 写入和紧凑化；镜像创建时只做稀疏元数据。后续阶段再把 zero/discard 作为独立写路径能力加入，并在文档中明确“compact 是操作，不是格式特性”。

### 4.3 Resize（扩容/缩容）

- 【规范/实现】`qemu-img resize [--preallocation=PREALLOC] [--shrink] FILENAME [+|-]SIZE`；缩小必须先由 guest 文件系统/分区工具缩容，否则数据丢失；缩容必须显式 `--shrink`；扩容后 guest 还需调整分区/文件系统；扩容时的 preallocation 可选。— <https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/tools/qemu-img.rst#L719>
- QEMU `qcow2_co_truncate`：新大小必须是 512 字节倍数；缩小会 discard 尾部 cluster、减少 L1 项、收缩 L1 表与 refcount table、截短文件尾部；扩大则增长 L1 表（可能需要新 L1 cluster 和 refcount）；最后更新 header `size`。— <https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L4128>
- 兼容性例外：v2 镜像若存在内部快照，QEMU **禁止 resize**（快照的 disk size 在 v2 中不保证记录），错误信息 “Can't resize a v2 image which has snapshots”；bitmap 也存在阻止 resize 的场景（`qcow2_truncate_bitmaps_check`）。— `block/qcow2.c` L4150-L4167，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L4150>。

【建议】第一阶段不支持 resize/truncate；后续把“扩容/缩容 + 元数据迁移 + 快照/bitmap 前置检查”作为独立阶段。

### 4.4 Internal snapshot 与 external snapshot

**Internal snapshot**

- 【规范】QCOW2 内部快照的基本原理是切换活动 L1 表：创建快照时复制当前 L1 表，并把该 L1 可达的所有 L2 table 和数据 cluster 的 refcount 加 1，这样后续写入因 refcount > 1 触发 COW，不污染旧快照；加载快照时，新活动 L1 以及其引用的所有 L2 表的 bit 63 必须根据 refcount 重新构造，因为非活动表中的 COPIED 不一定准确。— qcow2.txt L651-L665，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt#L651>。
- 快照表是一个连续区域，由 header 的 `nb_snapshots` 和 `snapshots_offset` 指向；每个条目 40 字节固定头 + 可变 extra data/id/name + 8 字节对齐 padding。固定字段包括：snapshot L1 offset、L1 size、ID 长度、name 长度、date sec/nsec、VM clock nsec、VM state size（32-bit）、extra data size；extra data 当前定义：64-bit vm_state_size_large（偏移 40–47）、disk_size（48–55）、icount（56–63）。规范要求 v3 镜像至少包含到字节 55（即至少前 16 字节 extra data）；未知 extra data 必须忽略。— qcow2.txt L670-L719，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt#L670>。
- 【实现】QEMU 限制 `nb_snapshots <= 65536`、快照表总长度 `<= 64 MiB`、每条 `extra_data_size <= 1024`；QEMU 读取时遇到超限直接 `-EFBIG`（修复模式例外）。— `block/qcow2.h` L44、L62、L65；`block/qcow2-snapshot.c` L129-L145、L223-L255，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2-snapshot.c#L129>。
- 内部快照与 v2：QEMU 5.2 允许 v2 创建快照，但降级/升级、resize 有额外限制（例如 v2 有快照不能 resize；v3 降 v2 要求快照 disk_size 与当前大小一致且 vmstate <= 32-bit）。— `qcow2_downgrade` L5225-L5250；`qcow2_co_truncate` L4158。
- VM state：快照可以保存 QEMU VM state，存储在虚拟磁盘末尾之外的 L1 项所描述的 cluster 中（类似 guest 数据）；VM state 内容对磁盘格式是 opaque 的，不能由独立 mkfs 插件凭空生成。

**External snapshot**

外部快照不是 QCOW2 内部的 snapshot table，而是 backing chain 上的 overlay 文件（见 4.1）：每次快照创建一个新 qcow2（或支持 backing 的格式）文件，令其 backing 指向当前活动镜像；上层管理工具负责命名/切换 `-drive` 或 QMP `blockdev-snapshot-sync`。QEMU 文档称之为 “external snapshot”，并提示 “The overlay files can generally be any format that supports a backing file, although QCOW2 is the preferred format...” — <https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/live-block-operations.rst#L66>；`qemu-nbd --snapshot` 也可创建临时外部 overlay（<https://www.qemu.org/docs/master/tools/qemu-nbd.html>）。

【建议】第一阶段不支持内部/外部快照。第二阶段可在 backing/COW 实现后支持外部快照（本质上是 overlay 创建 + 路径策略）；第三阶段再支持 disk-only 内部快照（创建/恢复/删除），VM state 快照默认不纳入第一方 mkfs 能力边界，除非后续明确要兼容 QEMU 的完整 VM snapshot 流程。

### 4.5 Persistent dirty bitmaps

- 【规范】bitmaps 扩展通过 autoclear bit 0 标示一致性；bitmaps extension 头 24 字节；每个 bitmaps directory 条目描述一个 bitmap 的类型（当前只有 type=1 dirty tracking）、粒度、名称、flags（in_use、auto、extra_data_compatible）、extra data、以及指向 bitmap table 的偏移/大小/大小上限。每个 bitmap 的粒度 `granularity = 1 << granularity_bits`，每 bit 对应虚拟盘的一段字节范围。— qcow2.txt L300-L323、L744-L882，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt#L300>、<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt#L744>。
- bitmaps extension 字段：`nb_bitmaps(u32)`、`reserved(u32 must 0)`、`directory_size(u64)`、`directory_offset(u64 cluster aligned)`；`nb_bitmaps>=1`，QEMU 上限 65535，directory size 上限 1024×65535 字节。— qcow2.txt L300-L323；`block/qcow2.c` L325-L406，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L325>。
- bitmap table 是一级结构（每个 bitmap table 可连续跨多个 cluster），其 8 字节项：bits 9–55 指向 data cluster（cluster 对齐）；offset=0 时 bit0=0 表示读取全 0，bit0=1 表示读取全 1；bits 1–8、56–63 保留。bitmap data 按 bit 映射，末尾未用 tail bits 必须为 0。— qcow2.txt L833-L882，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt#L833>。
- 【实现】QEMU 5.2 拒绝任何非零 bitmap extra data（“Bitmap extra data is not supported”），尽管规范允许在 `extra_data_compatible` 语义下存在未知 extra data；QEMU 的 granularity 只支持 9–31、name 长度 <=1023、bitmap table size <= 0x8000000 项、physical bitmap bytes <= 0x20000000；directory 条目 flags 保留位必须 0。— `block/qcow2-bitmap.c` L39-L61、L450-L490、L618-L620，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2-bitmap.c#L450>。
- 【实现/v2】QEMU 明确拒绝在 v2 中持久化 dirty bitmap：

  > “Cannot store dirty bitmaps in qcow2 v2 files”  
  > — `block/qcow2-bitmap.c` L1727-L1734，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2-bitmap.c#L1727>

  原因是 v2 没有 autoclear_features，无法区分“不支持 bitmap 的工具修改过镜像”与“bitmap 一致”。本地 QEMU 10.1 `qemu-img bitmap --add` 对 v2 实测返回同样错误。
- 兼容性：bitmaps 属于 v3-only；第三方实现（如 libqcow 文档）对 bitmaps 章节仍是 TODO；许多旧工具打开含未知 autoclear 位/bitmaps 的镜像后可能清除或丢弃 bitmaps。

【建议】第一阶段不支持 bitmaps；后续在 v3 基础上增加“只读识别/拒绝”先于“写入支持”；任何写入路径必须实现 `auto`/`in_use`、resize/snapshot 交互和 autoclear 一致性，成本较高。

### 4.6 Compression（deflate/zlib 与 zstd）

- 【规范】每个 L2 压缩项用 bit 62=1、bit 63=0；通过 `x = 62-(cluster_bits-8)` 拆分 host offset 与额外 512 字节扇区数。压缩数据本身不是完整的 guest cluster，解压必须持续到产生整个 cluster 的数据；最后一个扇区可能未用满，且下一个压缩 cluster 可能复用其尾部字节。— qcow2.txt L541-L592。
- **deflate/zlib**：`compression_type=0`（默认，字段可缺省或为 0）表示 deflate 压缩；QEMU 5.2 文档称其为 zlib，master 文档已澄清 “deflate compression type is called zlib in QEMU. However, clusters with the deflate compression type do not have zlib headers.”，即实际是 raw DEFLATE（RFC 1951），不是带 zlib header 的 zlib 流。— <https://www.qemu.org/docs/master/interop/qcow2.html>；v5.2 原文 L210-L223，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt#L210>。
- **zstd**：`compression_type=1`，要求 v3、incompat bit 3 置位且字段非 0；所有压缩 cluster 必须使用同一种压缩算法，不能混用；QEMU 构建时需 `CONFIG_ZSTD`，否则打开报 `-ENOTSUP`。— `validate_compression_type`，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L1256>；`qcow2_co_create` 对 v2 拒绝非 zlib 压缩，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L3525>。
- 【实现/qemu-img】`qemu-img convert -c` 生成压缩目标（qcow/qcow2）；文档说明 “The compression is read-only. It means that if a compressed sector is rewritten, then it is rewritten as uncompressed data.” — `qemu-img.rst` L424-L426，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/tools/qemu-img.rst#L424>。QEMU block 层也有压缩写路径（`qcow2_co_pwritev_compressed_part`），但重写已有压缩 cluster 时不能原地修改，需重新分配/解压。
- 【实现】读取压缩 cluster 的 QEMU 代码对 `csize` 做计算并向固定大小 `out_buf` 解压：`qcow2_co_preadv_compressed`，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L4634>。恶意镜像的 `coffset/csize` 可能越界、重叠或解压炸弹，必须由解析器校验。
- 兼容性：deflate 自早期 QEMU 就支持；zstd 只在较新 QEMU（5.2 在启用 zstd 时支持）中可用；第三方工具可能只支持 zlib，或将压缩视为只读。压缩和加密组合在 libqcow 文档中被标注为 “seems ... not supported at least by qemu-img”，不能用它作为规范结论，但实现时应显式拒绝不支持组合。
- 【社区】压缩相关样本：本地 QEMU 10.1 可用 `qemu-img convert -c` 生成；在 QEMU 5.2 VM 上可用同一命令验证。

【建议】第一阶段不生成也不解析压缩 cluster（遇到 `bit62=1` 返回 `UnsupportedFeature("compressed-cluster")`）；后续先实现 deflate 只读（带严格边界/炸弹防护），再考虑压缩写；zstd 作为更后阶段，且独立于默认 profile。

### 4.7 Encryption（AES 与 LUKS）

- 【规范】`crypt_method`: 0=none，1=AES，2=LUKS；header 和 metadata 永不加密，只有数据 payload 加解密。AES 使用 CBC + plain64 IV（以虚拟扇区号为 tweak）；LUKS 的算法由 LUKS header 指定，IV 以物理扇区号为 tweak。— qcow2.txt L403-L424，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt#L403>。
- **已知规范文档错误**：规范同段写 AES “with 256 bit keys”，但：
  - `qemu-img` 文档写 “128-bit AES-CBC” 并强烈警告其设计缺陷；— <https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/tools/qemu-img.rst#L787>
  - QEMU 实现 `crypto/block-qcow.c` 使用 `uint8_t keybuf[16]`，将口令前 16 字节直接作为 key、不足补 0，并以 `QCRYPTO_CIPHER_ALG_AES_128` 初始化 CBC；— <https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/crypto/block-qcow.c#L52>、<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/crypto/block-qcow.c#L66>
  - 社区 libqcow 也写 128-bit AES-CBC，并指出口令直接截取前 16 字符、不足补 0；— QCOW 文档 2.1 节。
  - 结论：规范文本 “256 bit” 是 errata；实现事实是 AES-128-CBC，且已在 QEMU 系统模拟器中出于安全原因不再支持（QEMU 5.2 `block/qcow2.c` L1472-L1485 对 whitelist 模拟器报 `-ENOSYS`，提示用 qemu-img convert 转为 raw LUKS 或无加密 qcow2）。
- qemu-img 文档列出的历史缺陷（【社区/实现】）：可预测 IV 易受 chosen-plaintext 攻击；口令直接作为 key 无 KDF/盐；无法在不克隆镜像的情况下改口令；多快照/多镜像复用 IV 带来 watermarking 风险；建议使用 dm-crypt/LUKS 等外部方案。— <https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/tools/qemu-img.rst#L791>
- **LUKS**：`crypt_method=2`，必须存在 `0x0537be77` FDE header pointer 扩展；扩展给出 LUKS header clusters 的 offset（cluster 对齐）和 length；LUKS 数据区/密钥材料都在 qcow2 内，QEMU 通过 `QCryptoBlock` 解密数据 cluster。— qcow2.txt L329-L400；`block/qcow2.c` L284-L324，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L284>。LUKS 的加密算法/密钥派生由 LUKS header 决定（不是 qcow2 格式的一部分），实现复杂度高、涉及密钥管理/密码库依赖。

【建议】第一阶段 `crypt_method` 必须为 0；遇到 1/2 均返回 `UnsupportedFeature("encryption")`，不尝试解密。后续默认也不建议在第一方插件内实现 AES；LUKS 若确需支持，应尽量复用成熟 LUKS 库/外部 cryptsetup 语义，并只做元数据容器，不要在插件里自制密码学。对“需要加密的 VM 盘”，更推荐把 LUKS/dm-crypt 放在 raw 层或外部存储层。

### 4.8 Dirty bit、Corrupt bit、Lazy refcounts

- **Dirty bit（incompat bit 0）**：表示 refcount 可能不一致；规范要求访问前扫描 L1/L2 修复 refcount。QEMU 只读打开不会自动修复；读写打开且非 `BDRV_O_CHECK` 时会自动调用 `qcow2_co_check_locked`（带 `BDRV_FIX_ERRORS` 与 `BDRV_FIX_LEAKS`）（源码 L1810-L1827）。修复可能耗时，且 `qemu-img check -r all` 文档明确提示 “with a higher risk of choosing the wrong fix or hiding corruption that has already occurred”（<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/tools/qemu-img.rst#L323>）。
- **Corrupt bit（incompat bit 1）**：表示任意结构都可能损坏，除非为了恢复一致性，否则禁止写入；QEMU 在 `BDRV_O_RDWR && !BDRV_O_CHECK` 时直接拒绝，`-EACCES`（源码 L1436-L1444）。QEMU 在运行期发现致命 corruption 时会调用 `qcow2_signal_corruption(..., fatal=true)` 置 corrupt bit 并令 BDS 不可用（源码 L5716-L5765，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L5716>）。
- **Lazy refcounts（compat bit 0）**：v3 only；写入时可将 refcount 更新推迟，并置 dirty bit。qemu-img 文档说明其权衡：“after a host crash, the reference count tables must be rebuilt, i.e. on the next open an (automatic) qemu-img check -r all is required, which may take some time.” — <https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/tools/qemu-img.rst#L838>。QEMU 打开时是否启用 lazy 还受 runtime 选项影响，但镜像 header 中的 compat bit 表示该特性可用；实现不能仅凭该位就认为 refcount 是延迟状态，需结合 dirty bit 判断。
- **Writes on corrupt / dirty**：第一方校验器应把 dirty 当作“需要显式修复/不可信 refcount”，把 corrupt 当作“只读或拒绝”；**绝不**在打开时自动重建 refcount 或清除 dirty/corrupt 位。第三方 `qemu-img check -r` 可以作为离线恢复工具，但不应成为插件默认行为。

### 4.9 Extended L2 Entries（子 cluster）

- 【规范】incompat bit 4 置位时启用；标准数据 cluster 分成 32 个连续子 cluster，大小为 `C/32`；压缩 cluster 没有子 cluster，压缩项的第二 64 位 bitmap 必须为 0。L2 项变成 128 位（两个 u64），L2 每表项数变成 `C/16`。前 64 位同标准 L2，但标准 descriptor 的 bit0 例外（不再使用 zero 位）；后 64 位：bits 0–31 为 32 个子 cluster 的 allocated 位，bits 32–63 为 32 个子 cluster 的 zero 位（bit x 对应子 cluster x）。— qcow2.txt L599-L649，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt#L599>。
- 语义：allocation 位为 1 的子 cluster 由 host cluster 中的数据提供，且 host cluster offset 字段必须有效；allocation=0、zero=1 的子 cluster 读取为 0 且忽略 backing；allocation=0、zero=0 则读 backing 或 0。alloc 与 zero 同一子 cluster 不能同时为 1（bitmap 上下 32 位不能有交叠）；压缩项 bitmap 必须为 0。host cluster offset 字段对“全部子 cluster 均未分配/为 zero”的 cluster 也可以有值（预分配），但读取仍按 bitmap。— 同上；QEMU `qcow2_get_subcluster_type` 在读取路径检测非法 bitmap 组合：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.h#L743>；master `check_refcounts_l2` 在检查路径补充 bitmap 校验：<https://gitlab.com/qemu-project/qemu/-/blob/master/block/qcow2-refcount.c#L1712>。
- 【实现】要求 `cluster_bits >= 14`（16 KiB），因为每个子 cluster 至少 512 字节；QEMU `qcow2_do_open` 检查 `subcluster_size < 512` 报错，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L1452>；`validate_cluster_size` 在 create 时也检查，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c#L3298>。
- 兼容性：v3-only（v2 无 feature 位）；QEMU 5.2 支持，但较早 QEMU 与多数第三方解析器（含 libqcow 的工作文档）没有完整语义；一旦设置 incompat bit，不支持的实现必须拒绝打开。适合细粒度零/丢弃和部分写，但大大增加每个 L2 项的校验复杂度。

【建议】第一阶段明确不支持；后续若要支持，先做只读解析和完整校验，再做写入/zero/discard，并默认仍使用普通 8 字节 L2 项。

### 4.10 External data file 与 data_file_raw

- 【规范】incompat bit 2 表示 guest 数据位于外部数据文件（按扩展 `0x44415441` 的文件名或上层参数定位），外部 cluster 不参与 qcow2 refcount；L2 标准 descriptor 的 host offset 必须等于 guest offset（固定 1:1）；不支持压缩 cluster 和内部快照。— qcow2.txt L106-L116，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt#L106>。
- autoclear bit 1（raw external data）进一步要求外部数据文件可脱离 qcow2 metadata 作为一致 raw 镜像读取；写入零必须写外部文件而非只改 L2 零标志；与 backing 不兼容；只有 incompat bit 2 设置时才允许。— qcow2.txt L157-L171，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt#L157>。
- `qemu-img` 文档警告：`qemu-img create -o data_file=...` 如果指定的文件已存在会导致数据丢失（会重新创建覆盖）；要复用已有外部文件应使用 amend。— QEMU master `docs/tools/qemu-img.rst` L904-L912，<https://gitlab.com/qemu-project/qemu/-/blob/master/docs/tools/qemu-img.rst#L904>；渲染页 <https://www.qemu.org/docs/master/tools/qemu-img.html>（`data_file`/`data_file_raw` 段）。
- 【实现】QEMU 对 data file 的路径解析同样没有沙箱；`data_file_raw` 要求 `preallocation=metadata`（`qcow2_co_create` 中会强制），L2 映射必须 1:1 且 offset=0 时依赖 COPIED 区分正常 cluster（见 3.1 引用）。

【建议】第一阶段不支持 external data file 和 data_file_raw；作为保持扩展兼容的保留能力，放到后续阶段或明确不实现。若实现，必须把外部数据文件路径纳入与 backing 相同的路径安全策略，并禁止覆盖已有文件。

### 4.11 Preallocation 与 host 文件系统特性（nocow）

- 【规范/实现】QEMU `qemu-img` 的 qcow2 preallocation 支持 `off`、`metadata`、`falloc`、`full`：
  - `metadata` 预分配元数据（L1/L2/refcount 及可能的零 cluster 映射），使后续写入更快、初始文件更大；
  - `falloc`/`full` 额外预分配数据空间；QEMU 的 `preallocate_co` 与 `qcow2_co_truncate` 处理它们；在 Windows 等缺少相应 fallocate 支持的环境，`full` 可能失败（本地 QEMU 10.1 Windows 实测报 “Unsupported preallocation mode 'full'”）。— qemu-img.rst L831-L837；`block/qcow2.c` L4225-L4300。
  - backing + preallocation 在非 ext L2 情况下被 QEMU 拒绝（“Backing file and preallocation can only be used at the same time if extended_l2 is on”），这是 QEMU 实现约束，不是 QCOW2 规范错误。— `block/qcow2.c` L3450-L3457。
- `nocow` 是 Linux btrfs 上的宿主文件属性优化（`qemu-img create -o nocow=on` 设置 NOCOW 文件属性），不是 QCOW2 磁盘格式字段；对其他文件系统无效，对已有非空文件通常也无效。— qemu-img.rst L849-L865，<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/tools/qemu-img.rst#L849>。

【建议】第一阶段只支持 `preallocation=off`；不实现 `nocow`（交由宿主文件系统/上层处理）。preallocation 和 backing 的 ext L2 交互在后续阶段再评估。

### 4.12 功能取舍汇总（细节见第 8 节）

| 功能 | 格式支持版本 | 第一阶段 | 主要理由 |
| --- | --- | --- | --- |
| standalone 空镜像（普通 L2、16-bit refcount） | v2/v3 | ✅ 必须 | 最小可用闭环，风险可控 |
| backing / external snapshot | v2/v3 | ❌ 后续 | 路径安全、链解析、COW/read 依赖 |
| COW 写入 / 数据面读写 | v2/v3 | ❌ 后续 | mkfs 插件第一阶段不承担数据面 |
| zero cluster / discard / compact | v3（zero/discard）；compact 为运维操作 | ❌ 后续 | 需写路径与 host discard 语义 |
| resize / truncate | v2/v3（带限制） | ❌ 后续 | 涉及 L1/refcount 迁移、snapshot/bitmap 检查 |
| internal snapshot / VM state | v2/v3 | ❌ 后续（VM state 默认不纳入） | 共享 refcount/COW、opaque VM state |
| persistent dirty bitmaps | v3 only | ❌ 后续 | autoclear/一致性/工具兼容复杂 |
| compression deflate/zstd | v2/v3（zstd v3 only） | ❌ 后续 | 压缩偏移边界、解压炸弹、只读语义 |
| encryption AES/LUKS | v2/v3 | ❌ 不纳入首选 | 旧 AES 不安全；LUKS 依赖密码学栈 |
| lazy refcounts / dirty / corrupt | v3（lazy） | ❌ 不支持（校验时 fail-closed） | 崩溃恢复与自动修复风险 |
| extended L2 | v3 only，C>=16 KiB | ❌ 后续 | 128-bit 项/32 子 cluster 复杂度 |
| external data file / raw data | v3 only | ❌ 后续或不做 | 路径安全、1:1 映射、与 backing 冲突 |
| 旧 QCOW v1 | 旧 `qcow` | ❌ 永不纳入 qcow2 插件 | 独立旧格式，只有转换价值 |

---

## 5. 推荐的第一方 QCOW2 领域模型

### 5.1 设计原则

1. **以 QCOW2 自身的实体为中心**：Header、Extension、ClusterGeometry、L1Table、L2Table、ClusterDescriptor、RefcountTable、RefcountBlock、BackingReference、SnapshotDirectory、BitmapDirectory、ExternalDataFileReference；不引入来自其他镜像格式的抽象。
2. **线格式（wire）与语义模型分离**：decoder 只负责大端字段到强类型值对象；model 不直接做文件 I/O；validator 负责边界和不变量；planner 负责布局和容量。
3. **能力（capability）与策略（policy）分离**：`FeatureProfile` 描述格式能力/支持等级；`BackingPolicy`、资源上限、路径规则是独立策略层，改变策略不需要改变 wire 模型。
4. **所有地址/长度用带单位的值对象与 checked arithmetic**：`ByteOffset`、`ByteLength`、`ClusterIndex`、`GuestOffset` 等概念上区分；任何 `offset + length`、`count * size` 都先检查溢出和上限。
5. **fail-closed**：未知 incompat bit、不支持的已知 feature、结构损坏、策略拒绝都产生明确错误；绝不写回、自动修复或静默忽略语义性字段。
6. **读写能力按阶段解锁**：mkfs 只需要“规划 + 写入最小元数据”；数据面读写/COW/快照等作为同一领域模型上的增量能力，不把未实现的能力伪装成“忽略即可”。

### 5.2 实体与职责

| 实体（概念） | 关键内容 | 职责 / 关键不变量 |
| --- | --- | --- |
| `Qcow2Image` | 根聚合：Header、Extensions、BackingReference?、L1Table、RefcountTable、SnapshotDirectory?、BitmapDirectory?、ExternalDataFileReference?、`FileLayout`、`FeatureProfile` | 提供统一入口；构造时校验所有引用在同一文件命名空间内；不持有未经验证的原始路径 |
| `Qcow2Header` | 全部 header 字段；版本相关字段用 sum type/optional 表达（v2 无 feature 字段，隐式 order=4/header_length=72） | 保持字段偏移和端序；长度/对齐/版本/feature 依赖；未知附加字段保留原始字节（若未来重写） |
| `ClusterGeometry` | `cluster_bits`、`cluster_size`、`l2_entry_size`、`l2_entries_per_table`、`l2_coverage_bytes`、`max_l1_entries`、`subclusters_per_cluster`（普通=1，extL2=32） | 由 cluster_bits 推导，禁止非法组合；所有容量/索引计算只通过它进行，防止移位溢出 |
| `FeatureSet` | `incompatible`、`compatible`、`autoclear` 三个位集合，及 `CompressionCodec`、`RefcountWidth` | 解析出已知/未知位；能回答 `requires`/`supports`；未知 incompat 在任何 I/O 前拒绝 |
| `HeaderExtension` | 枚举：`End`、`BackingFormat(String)`、`FeatureNameTable(Entry[])`、`BitmapsDirectoryRef(Ext24)`、`CryptoHeaderRef(Offset,Length)`、`ExternalDataFileName(String)`、`Unknown(type,bytes)` | 维持顺序/唯一性/8 字节对齐/边界；未知扩展原始字节保留；字符串扩展不假定 NUL 结尾 |
| `BackingReference` | 原始名字字节、可选 format 字符串、来源（header 字段 + extension） | **只表示格式中存的引用，不解析路径**；解析/打开交由 `BackingResolver` + `BackingPolicy` |
| `L1Table` / `L1Entry` | `l1_size`、`table_region`、每项 `{ l2_table_ref? , copied_hint }` | 起始 cluster 对齐；表大小 <= 上限且覆盖 `virtual_size`；reserved 位为 0；offset < 2^56 |
| `L2Table` / `L2Entry` | 一个 cluster 的表项；每项 `{ descriptor: ClusterDescriptor, copied_hint, subcluster_bitmap? }` | 恰好一个 cluster；标准/扩展项宽度随 profile；reserved 位/对齐/bitmap 冲突检查；不把 copied 当权威 |
| `ClusterDescriptor` | 枚举：`Unallocated`、`ZeroPlain`、`ZeroAllocated(HostClusterRef)`、`Normal(HostClusterRef)`、`Compressed(CompressedExtent)`、`SubclusterMap(AllocBits,ZeroBits,HostClusterRef?)`（extL2） | 映射到精确读取语义/refcount 行为；非法组合（如 alloc∩zero、v2 zero、压缩+copied）在构造时拒绝 |
| `HostClusterRef` | `ByteOffset`（cluster 对齐）、cluster index；范围 `< 2^56`、所在 cluster 完整/尾部策略显式 | 任何写入/L2 引用必须通过分配器生成的合法 ref；与 `FileLayout` 范围不重叠 |
| `CompressedExtent` | host offset、压缩占用的 512B 扇区数（含首扇区）、有效位宽/上限 | offset 不要求对齐；`coffset + csize <= file_size`；解压输出上限 `cluster_size`；checksum/错误传播明确 |
| `RefcountTable` / `RefcountBlock` / `Refcount` | refcount table 区域；每个 block 的 cluster 区域；宽度相关的 `Refcount`（free/unique/shared/raw） | 自覆盖；每个被引用 cluster 的 refcount >= 1；refcount 上限检查；table 项 reserved 位/对齐；block 数覆盖所有已用 host cluster |
| `RefcountPlanner` | 输入 `ClusterGeometry` + 已计划区域；输出 `T`（table clusters）、`B`（block clusters）与分配固定点 | 负责 3.5 的最小固定点计算；检查 8 MiB table 上限；不依赖文件系统空洞 |
| `FileRegion` / `FileLayout` | 类型化区间：`HeaderCluster`、`RefcountTable`、`RefcountBlock`、`L1Table`、`L2Table`、`DataCluster`、`SnapshotTable`、`BitmapDirectory`、`BitmapTable`、`BitmapData`、`CryptoHeader`、`ExternalDataFileRef` | 所有区域 cluster 对齐/长度合法/在文件内；除合法共享（由 refcount 表达的快照共享 L2/data）外不得重叠 |
| `SnapshotDirectory` / `SnapshotEntry` / `InactiveL1` | 快照表条目、每个快照的 L1 区域、`l1_size`、ID/name、时间、VM state size、disk size、icount、unknown extra bytes | 表在界内且 <=64 MiB；每项对齐/长度/extra<=1024；活动/非活动 L1 分离；共享 cluster 只通过 refcount 表达 |
| `BitmapDirectory` / `BitmapEntry` / `BitmapTable` | bitmaps 扩展、directory 条目、granularity、name、flags、table 项、data 区域 | autoclear 一致性；表项 offset/保留位；tail bits 为 0；与 refcount/overlap 一致 |
| `ExternalDataFileReference` | 外部数据文件名 + incompat bit 2/autoclear bit 1 状态 | 与格式文件分离；路径安全策略同 backing；1:1 offset 约束；写入/零语义需同步 |
| `FeatureProfile` / `CapabilityReport` | 支持级别（core-v2/v3、backing、snapshots、...）与镜像实际使用的能力 | 将“文件合法”与“本实现支持”分开报告；`Unsupported` 不等同于 `Corrupt` |
| `ValidationReport` | 按严重度：`Warning`、`UnsupportedFeature`、`Corrupt`、`PolicyDenied`、`IoError`；带 region/offset/原因/修复建议 | 只读校验可产出完整报告；写路径要求报告无 blocker；不做自动修复 |
| `LayoutPlan` / `WriteOp` | mkfs 规划出的区域顺序、初始零/非零内容、refcount 期望、最终文件大小；写操作列表 | 写入前可完整 dry-run/校验；header 最后写；支持临时文件原子发布 |
| `BackingResolver`（接口） | 输入 `BackingReference` + 当前镜像路径 + `BackingPolicy`；输出解析后的句柄或拒绝 | 独立于格式模型；禁止默认跟随；可做白名单、深度、环路、canonical path 检查（见 6.3） |

> 说明：这些是**领域概念**而非代码结构；实现语言中可用结构体/枚举/接口/模块表达，但职责边界和值语义应保持。特别是 `BackingReference` 与 `BackingResolver` 必须分离：格式只能规定“字符串存在”，安全边界由策略决定。

### 5.3 关系图

```text
Qcow2Image
├── Qcow2Header ── ClusterGeometry / FeatureSet
├── HeaderExtension[] ── BackingFormat / FeatureNameTable / BitmapDirRef / CryptoRef / ExternalDataRef / Unknown
├── BackingReference? ──(resolver+policy)──> [external backing chain: 只读，后续阶段]
├── L1Table ── L1Entry[] ──> L2Table (1 cluster)
│                              └── L2Entry[] ──> ClusterDescriptor
│                                                 ├── Unallocated / ZeroPlain / ZeroAllocated
│                                                 ├── Normal ──> HostClusterRef ──> Data cluster region
│                                                 └── Compressed ──> CompressedExtent ──> file region
├── RefcountTable ── RefcountTableEntry[] ──> RefcountBlock (1 cluster)
│                                                   └── Refcount[]  (按 HostClusterRef/元数据 cluster 计数)
├── SnapshotDirectory? ── SnapshotEntry[] ──> InactiveL1 ──> 共享 L2Table / Data cluster (refcount >= 2)
├── BitmapDirectory? ── BitmapEntry[] ──> BitmapTable ──> BitmapData
├── ExternalDataFileReference? ──(resolver+policy)──> [external raw data file，后续阶段]
└── FileLayout: Region[]（元数据/数据区间，负责对齐、边界、重叠检查）
```

### 5.4 三条处理管线

#### 5.4.1 mkfs 创建管线（第一阶段核心）

```text
CreateRequest (version, virtual_size, cluster_size, overwrite_policy, ...)
   │
   ├─ 参数校验：版本 ∈ {2,3}，cluster_bits ∈ [9,21]，virtual_size>0 且 %512==0，不改写不支持的选项
   ├─ 能力裁剪：只接受 minimal profile；拒绝 backing/bitmap/snapshot/compression/encryption/extL2/...
   ├─ ClusterGeometry + 容量检查（L1/refcount 上限、2^56 host 偏移、INT64_MAX）
   ├─ RefcountPlanner：求固定点 T/B；生成 FileLayout（header→refcount table→refcount blocks→L1）
   ├─ 生成 LayoutPlan / WritePlan：各区域内容（header/扩展 END、空 L1、refcount 表/块）
   ├─ 预校验：用同一 Validator 对内存中的元数据或临时文件做 dry-run（refcount 自覆盖、无重叠）
   ├─ 写入临时文件（写元数据、最后写 header；fsync；可选验证）
   └─ 原子发布（同目录 rename；已有文件按 overwrite_policy 决定失败或显式替换）
```

#### 5.4.2 打开/探测/校验管线（第一阶段同时提供）

```text
Probe (magic/version) → HeaderDecoder（v2/v3 分支）
   → ExtensionScanner（边界/唯一性/长度/END/未知保留）
   → FeatureProfile 判定（未知/不支持 → UnsupportedFeature；不进入数据面）
   → TableDecoder/L1/L2/Refcount/Snapshot/Bitmap（仅解析受支持 profile 需要的部分）
   → StructuralValidator（bounds/alignment/reserved/refcount/overlap）
   → PolicyGate（backing/external data 路径策略；第一阶段直接拒绝）
   → CapabilityReport + ValidationReport
```

关键点：**“不支持的 feature” 与 “镜像损坏” 分开报告**。例如含 backing 的合法 QEMU 镜像应返回 `UnsupportedFeature(backing)`，而不是 `Corrupt`；这样上层可以给出“请转换/升级插件”的正确提示，且不会误触发修复流程。

#### 5.4.3 后续写路径（第二/三阶段）

写路径必须围绕三个事务性组件构建：

- `ClusterAllocator`：按 `ClusterGeometry` 找空闲 cluster（refcount=0），遵守 `< 2^56` 和文件扩展限制；为 L2/数据/元数据分配；维护自覆盖的 refcount 元数据扩展。
- `CowWriter`：判断 `cluster_needs_new_alloc`（未分配/zero/compressed/refcount>1/COPIED=0 的已分配 cluster）；计算部分写的前后 COW 区域；先读旧数据（含 backing 回退）→ 写新 cluster → 更新 L2/refcount → 递减旧 refcount；写顺序和 flush 边界必须可恢复（不能出现 L2 指向未建立 refcount 的 cluster）。
- `MetadataUpdater`：L1/L2/snapshot table/bitmap directory/header 的重写；预留第一 cluster 空间；未知 header 字段/扩展保留；冲突/重叠检查；任何失败后不留下半更新的可写状态。
- 快照/bitmap/resize 作为独立 manager 构建在上述组件上；它们不能绕过 `FileLayout`/refcount/overlap 校验。

### 5.5 核心不变量清单

1. `cluster_bits` 与 `cluster_size` 一致且在支持范围；`l2_entry_size` 与 extL2 一致；`subcluster_size = cluster_size / 32` 若启用 extL2 则 >=512。
2. `l1_size * 8` 在界内且 L1 覆盖 `virtual_size`；L1 table 起始 cluster 对齐；每个非零 L1 项的 L2 table 恰好占 1 个 cluster 且 cluster 对齐、offset < 2^56。
3. 每个 L2 项按 profile 解码合法：reserved 位 0、offset 对齐/范围合法、压缩项不置 COPIED、v2 不出现 zero 位、extL2 bitmap 不冲突。
4. `header.size`（虚拟大小）与 guest 地址计算一致；所有 host 偏移/长度满足 `INT64_MAX` 和 2^56 约束。
5. 所有已分配 host cluster（含元数据自身）的 refcount >= 1；引用它的 L2/L1/refcount 关系在忽略 COPIED 后与 refcount 一致；refcount 增量不溢出。
6. 除快照合法共享的 L2/data（refcount >= 2）外，`FileRegion` 之间无重叠；header 首 cluster、refcount 表/块、L1、快照表、bitmap 目录不被数据或其它表覆盖。
7. `backing_file_offset`/extensions 完全位于第一个 cluster；未知扩展/header 字段如果保留则在模型中有原始字节；扩展区以 END 或 backing offset 为界。
8. `FeatureSet` 与版本一致：v2 无 v3 字段；incompat/autoclear/bitmap/compression/LUKS 字段之间依赖关系满足规范；未知 incompat 不得通过。
9. 写操作前 `ValidationReport` 无 blocker；`Corrupt`/`Dirty`/`Unsupported` 不被自动修复或静默清除。

### 5.6 错误模型与能力报告

- `UnsupportedVersion`（如 v1、version 4/未知）
- `UnsupportedFeature`（backing、snapshots、bitmaps、compression、encryption、extL2、external data、lazy refcounts、未知 incompat 等）
- `CorruptMetadata`（magic/边界/对齐/reserved/refcount/重叠/解压越界等）
- `PolicyDenied`（路径逃逸、绝对路径、protocol、深度/环、超出配置上限）
- `IoError` / `OutOfSpace` / `WouldOverwrite`
- `FeatureProfile` 可分层：`core`（header/L1/L2/refcount 基础）、`v3-zero`、`v3-lazy`、`backing`、`snapshots`、`bitmaps`、`compression`、`extl2`、`external-data`、`encryption`；每个能力有 `ReadOnly/ReadWrite` 级别，第一阶段仅 `core` 的创建 + 只读校验/探测。

---

## 6. 恶意/损坏镜像的元数据校验与安全边界

### 6.1 威胁模型与安全原则

不可信 QCOW2 镜像可能来自用户上传、下载、共享存储、迁移或恶意构造的备份。攻击面包括：

1. **越界读写/整数溢出**：伪造 offset/size/count 使 `offset + length` 回绕，指向 header/其他元数据之外，或读取宿主进程内存。
2. **资源耗尽**：巨大的 `l1_size`/`refcount_table_clusters`/snapshot 数/bitmap 目录导致巨量分配或循环；压缩炸弹；极深 backing 链或环路；巨大虚拟大小反复遍历。
3. **元数据破坏/混淆**：L1/L2 指向元数据自身并允许覆盖；重复引用/泄露；reserved 位/未对齐偏移；refcount 与真实引用不一致。
4. **路径/协议滥用**：backing 或 external data 的绝对路径、`..`、协议 URL、符号链接/重解析点、UNC/驱动器路径导致任意宿主文件读取或网络访问。
5. **静默修复/数据破坏**：在 dirty/corrupt/结构错误时自动“修复”或写回，导致二次破坏或掩盖攻击痕迹。
6. **解析器差异**：QEMU 5.2 与最新 QEMU/第三方工具检查项不一致，导致“一个工具能开，另一个崩溃/误读”。

原则：**先验证、后分配、再访问**；**所有算术 checked**；**不自动跟随外部引用**；**不自动修复**；**把不支持与损坏区分**；**只读默认，写入需要显式授权且报告无 blocker**。

### 6.2 元数据校验清单

下表把规范要求、QEMU 参考行为和建议插件动作放在一起。所有检查都应在任何解引用/分配前完成，或在边界处即时完成。

#### 6.2.1 Header、版本、扩展与 feature

| # | 校验项 | 规范/实现依据 | 插件动作（第一阶段） |
| --- | --- | --- | --- |
| H1 | 文件至少有 72 B；读得的 magic == `QFI\xfb`；version ∈ {2,3} | qcow2.txt L13-L21；`qcow2.c` L1325-L1334 | 不满足即 `CorruptMetadata`；version=1 单独 `UnsupportedVersion("qcow-v1")`；version 其他 `UnsupportedVersion` |
| H2 | `cluster_bits` ∈ [9,21]；若是 v3 且 extL2 则 >=14；2 的幂 cluster 大小 | qcow2.txt L36-L47；`qcow2.c` L1339-L1348、L1452、L3290 | 拒绝；先限制范围再计算 `1<<bits` |
| H3 | v2：`header_length` 隐式 72；v3：文件至少含 104 B，`header_length >= 104`、为 8 的倍数、`<= cluster_size`、`offset+header_length <= file_size` | qcow2.txt L89-L185；`qcow2.c` L1365-L1374（QEMU 未检查 8 倍数） | 严格检查 8 倍数和文件边界；不满足 `CorruptMetadata` |
| H4 | v3 的 `refcount_order <= 6`；v2 固定 4；若第一阶段只支持 16-bit，则 `refcount_order != 4` → 不支持 | qcow2.txt L174-L179；`qcow2.c` L1459-L1467 | 第一阶段返回 `UnsupportedFeature("refcount-width")`，不要按错误宽度读取 |
| H5 | v3 三个 feature mask 的未知/不支持组合：未知 incompat 拒绝；已知不支持的 incompat（dirty/corrupt/extL2/data file/compression）按策略拒绝；corrupt 一律不可写 | qcow2.txt L95-L128；`qcow2.c` L1424-L1444 | 未知/不支持 → `UnsupportedFeature` 或 `Corrupt` 按定义；dirty/corrupt 单独报告且禁止写入 |
| H6 | `autoclear_features` 依赖：bitmaps bit 0 必须有 bitmaps extension；raw external data bit 1 仅当 incompat data file bit 2 且无 backing；未知 autoclear 位写前清除 | qcow2.txt L141-L172；`qcow2.c` L1722-L1727；`qcow2-bitmap.c` L1727-L1734 | 第一阶段遇到任何 autoclear 非零位（除仅只读探测可告警）返回 `UnsupportedFeature`；不写回清理 |
| H7 | `compression_type`：仅当 `header_length > 104` 存在；若 incompat bit 3 设置则存在且非 0；若默认 zlib 则不存在或为 0；仅支持 0/1；zstd 需 v3 + bit3 | qcow2.txt L210-L223；`qcow2.c` L1256-L1290、L1413-L1419 | 解析后若任何压缩类型/bit 组合不合法 → `CorruptMetadata`/`UnsupportedFeature`；第一阶段拒绝压缩 |
| H8 | `crypt_method` ∈ {0,1,2}；AES/LUKS 的扩展要求（LUKS 必须有 FDE 扩展；非 LUKS 不得有） | qcow2.txt L60-L65、L329-L347；`qcow2.c` L284-L295 | 非 0 → `UnsupportedFeature("encryption")`；若 crypt=2 缺/多 FDE 扩展也分别报告格式错误/不支持 |
| H9 | `backing_file_offset`：0 表示无 backing；非 0 时必须位于首 cluster 内；`backing_file_size <= 1023` 且 `offset + size <= cluster_size`；无 backing 时规范称 size “Undefined”，本 profile 建议要求为 0；字符串可无 NUL | qcow2.txt L23-L34；`qcow2.c` L1390-L1398、L1686-L1703 | 第一阶段一旦发现 backing 引用 → `UnsupportedFeature("backing-file")`，**不解析/不打开**；格式越界仍报 `CorruptMetadata` |
| H10 | 扩展区扫描：从 `header_length` 到 `min(backing_file_offset, cluster_size)`；每个扩展 `offset+8 <= end`，`len <= end - offset - 8`，padding 后继续；END(type=0) 或扫描结束；已知类型长度精确；未知类型可跳过；同类型重复（规范最多一次）拒绝 | qcow2.txt L234-L266；`qcow2.c` L195-L246 | 越界/长度错误/重复关键扩展 → `CorruptMetadata`；未知扩展在无 incompat 影响时可保留并告警（或按 profile 拒绝写入） |
| H11 | Header padding / 保留位：`header_length` 内未定义 padding 应为 0；v3 额外字段（header_length>112）若未知且无对应 incompat 位，可忽略但写回时保留原始字节 | qcow2.txt L197-L232；`qcow2.c` L1378-L1388（读取未知 header 字段并保留） | 记录并按策略处理：读可容忍但报告 warning；写路径若不支持保留则拒绝；严格校验可 reject 非零 padding（需与兼容性权衡） |
| H12 | `l1_size`、`refcount_table_clusters`、`nb_snapshots`、bitmap 计数的范围与 `offset+len` 溢出、cluster 对齐、文件边界 | qcow2.txt L67-L93；`qcow2.c` L1512-L1560；`qcow2_validate_table` L656-L675 | 全部 checked；超出 QEMU/插件上限 → `UnsupportedFeature`/`Corrupt`；table offset 未对齐 → `CorruptMetadata` |
| H13 | 表区间不得重叠 header 首 cluster、其他表、快照表、bitmap directory（合法共享仅由快照 refcount 共享 L2/data）；`offset+size` 不得超出文件（QEMU checker 对最后一个半分配 cluster 有 `<1 cluster` 例外） | `qcow2_check_metadata_overlap`，`qcow2-refcount.c` L2670-L2800；`qcow2_inc_refcounts_imrt` L1510-L1545 | 用 `FileLayout` 做区间交叉检查；对半分配末尾严格建模，默认拒绝无法解释的越界 |

#### 6.2.2 L1/L2、descriptor 与压缩/zero/extL2

| # | 校验项 | 规范/实现依据 | 插件动作（第一阶段） |
| --- | --- | --- | --- |
| M1 | L1 项：保留 bits 0–8、56–62 必须 0；offset bits 9–55；非零 L2 表 cluster 对齐、offset < 2^56、`offset+C <= file_size`（或合法性建模）；`l1_size` 覆盖虚拟大小 | qcow2.txt L522-L539；master `check_refcounts_l1` L1926-L1947（5.2 检查对齐/边界但未检查所有保留位，见 6.6）；`qcow2_validate_table` | 全部拒绝 reserved/未对齐/越界；L1 项指向的 L2 表必须与 `FileLayout` 中注册区域一致；COPIED 不一致先报 warning，不作为读取权威 |
| M2 | L2 标准项 reserved bits 1–8、56–61 必须 0；标准/零项 offset 必须 cluster 对齐且 <2^56；offset=0 且 bit63=1 仅允许 external data file（第一阶段禁止） | qcow2.txt L541-L572；master `check_refcounts_l2` L1712-L1718；`qcow2-cluster.c` L670-L700 | 检查 reserved/对齐/越界；v2 出现 bit0 zero → Corrupt；external data 组合 → Unsupported/Corrupt |
| M3 | v2 不得出现 ZeroPlain/ZeroAlloc；ZERO 仅 v3 且非 extL2 使用 bit0；Zero-alloc 必须有合法已分配 cluster 并计入 refcount；Zero-plain 不占 cluster | qcow2.txt L553-L561；`qcow2-cluster.c` L643-L648；`qcow2.h` L708-L732 | 严格按版本；第一阶段验证器可识别 zero 语义但读数据面可暂不实现；v2 zero 判 Corrupt |
| M4 | 压缩项：bit63 必须 0；v2/v3 均不得与 external data 共存；压缩 offset 超出 55 位的位为 0；有效位数≤min(56, x)；`csize` 扇区数 ≥1、`coffset+csize <= file_size`；解压输出达到且不超过 `cluster_size`，处理尾部共享扇区 | qcow2.txt L575-L592；`qcow2.c` L4634-L4670；`qcow2-refcount.c` L1622-L1640 | 第一阶段遇到压缩项 → `UnsupportedFeature("compressed-cluster")`，但在返回前仍需做边界校验；后续支持时必须做解压炸弹防护 |
| M5 | extL2：仅 v3；`cluster_bits>=14`；L2 项 128 bit；alloc/zero bitmap 不能同一子 cluster 同时为 1；压缩项第二 u64 必须 0；allocated 子 cluster 的 host offset 必须有效且对齐；未分配 cluster 的 alloc bitmap 必须 0；子 cluster 大小≥512 | qcow2.txt L599-L649；`block/qcow2.h` L743-L795；master `block/qcow2-refcount.c` L1712-L1795（5.2 读取路径的 `qcow2_get_subcluster_type` 也会返回 INVALID，但 5.2 `qemu-img check` 覆盖较弱） | 第一阶段直接 `UnsupportedFeature("extended-l2")`；不做子 cluster 数据访问 |
| M6 | L2 表必须恰好一 cluster，起始 cluster 对齐、完整位于文件内；同一 L2 表被多个 L1 引用只在快照/共享语义下合法并由 refcount 表达；不把 inactive L1/L2 的 COPIED 当真 | qcow2.txt L490-L539、L657-L664；`qcow2-cluster.c` L629-L634 | 校验边界/对齐；跨快照共享走 refcount 校验；COPIED 与 refcount 不一致只作为 hint 异常，不直接作为读取依据 |
| M7 | `qcow2-check` 中 QEMU 5.2 可能未覆盖的保留位：插件必须自行检查 L1/L2/refcount table/bitmap table 保留位，不依赖 5.2 `qemu-img check` | master `check_refcounts_l2` L1712-L1714、`check_refcounts_l1` L1926-L1928、refcount table L2116-L2128；5.2 对应段无这些保留位检查 | 第一方 validator 必须实现；外部测试中分别用 QEMU 5.2 与 10.1 验证行为差异 |

#### 6.2.3 Refcount、快照、bitmap 与重叠

| # | 校验项 | 规范/实现依据 | 插件动作（第一阶段） |
| --- | --- | --- | --- |
| R1 | Refcount table：offset cluster 对齐；clusters 数合法且 `bytes <= 8 MiB`；`offset+bytes` 在文件内；每项 reserved bits 0–8=0；非零项指向 cluster 对齐的 refcount block；每个 block 恰好一 cluster 且在文件内 | qcow2.txt L430-L483；`qcow2.c` L1512-L1524；`qcow2-refcount.c` L1998-L2015、L2110-L2130（master 检查 reserved） | 全部检查；refcount table 自身、blocks 自身必须被 refcount 覆盖；不接受“按需重建”作为读取前提 |
| R2 | 读取所有可达 host cluster（header、L1、L2、数据、refcount table/block、snapshot、bitmap）计算期望 refcount；与实际 refcount 比较：引用但 refcount=0/偏小 → corruption；无引用但 refcount>0 → leak（不一定是 corrupt）；refcount 超限 → overflow corruption | 规范 L430-L480；`qcow2-refcount.c` L2530-L2660；`qemu-img check` 退出码文档 L338-L351 | 第一阶段对 standalone 空镜像要求精确一致；后续支持时报告 leak 与 corrupt 分离；不自动修复 |
| R3 | COPIED 与 refcount：活动 L1/L2 的 bit63 应仅在 refcount==1 时置 1；压缩项不能置 1；inactive 表忽略/重算 | qcow2.txt L534-L545、L661-L664；`check_oflag_copied` `qcow2-refcount.c` L1860；`qcow2-refcount.c` L1628-L1633 | 不一致报 warning/可选修复提示；不因为 COPIED=1 就跳过 refcount/COW 检查（防伪造优化位） |
| R4 | 元数据重叠：header 首 cluster、active L1、refcount table、refcount blocks、snapshot table、inactive L1/L2、bitmap directory 与数据/L2 表不得被非法覆盖；合法共享仅限快照共享的 L2/data；`qcow2_pre_write_overlap_check` 在写前强制 | `qcow2_check_metadata_overlap` L2670-L2800；`qcow2_pre_write_overlap_check` L2815-L2845 | 用区间集合做 O(n log n) 检查并验证所有区域归属；发现覆盖 → Corrupt/PolicyDenied |
| R5 | 快照表：`nb_snapshots <= 65536`、总大小 <=64 MiB、`snapshots_offset` cluster 对齐、表在文件内；每项 40 B 头、extra<=1024、id/name 长度和总长度无溢出且不越界；条目 8 字节对齐；每个 snapshot L1 offset cluster 对齐、l1_size 合法且不越界；v3 extra data 至少到 disk_size；unknown extra 忽略；快照引用的 L1/L2/data 计入 refcount | qcow2.txt L670-L719；`qcow2.c` L1529-L1542；`qcow2-snapshot.c` L79-L260；`qcow2-refcount.c` L2140-L2160 | 第一阶段发现 `nb_snapshots>0`/快照表非法 → `UnsupportedFeature("internal-snapshot")`（或 Corrupt，按结构检查先后）；不读取 VM state |
| R6 | Bitmaps：扩展长度 24、reserved=0、nb_bitmaps>=1 且<=65535、directory offset cluster 对齐、directory size<=64 MiB；每项 table offset cluster 对齐、table size 合法、flags 保留位 0、type=1、granularity QEMU 9–31（规范 0–63）、name>0 且<=1023、extra_data_size（QEMU 仅支持 0）、name 唯一；bitmap table 项 reserved/对齐/offset 或全 0/全 1 合法；tail bits 为 0；autoclear bit 与扩展一致 | qcow2.txt L300-L323、L744-L882；`qcow2.c` L325-L406；`qcow2-bitmap.c` L450-L490、L572-L645；规范 vs QEMU extra data 差异见 4.5 | 第一阶段 `UnsupportedFeature("bitmaps")`；若 autoclear/扩展不一致则报 Corrupt/Unsupported；不做 bitmap 数据读取 |
| R7 | 加密扩展/数据：crypt_method=2 必须有 FDE 扩展，offset cluster 对齐、length 合法且 header 区域在文件内；crypt_method≠2 不得有 FDE 扩展；LUKS 参数解析不能越界 | qcow2.txt L329-L347；`qcow2.c` L284-L295 | 第一阶段直接拒绝 encryption；若结构越界先报 Corrupt |
| R8 | 文件末尾/半分配最后 cluster：QEMU 允许最后一个 cluster 部分写入/引用不超过一个 cluster 的尾部（`offset+size-file_len < cluster_size`），refcount 检查与 `qcow2_inc_refcounts_imrt` 有专门分支 | `qcow2-refcount.c` L1510-L1530；`qcow2-snapshot.c` / libqcow 提到最后 cluster 可小于 cluster size | 读取路径必须显式建模“EOF 在最后 cluster 中间”的语义；不要把越界部分当已初始化数据；写入路径默认要求完整 cluster（或严格按 QEMU 语义零填充） |

### 6.3 Backing / external data 路径安全策略（建议）

QEMU 的宽松行为（相对/绝对/protocol 全部接受）适合通用虚拟机管理，但对不可信镜像/自动插件不安全。建议把路径策略作为独立配置，并遵守以下**最低安全规则**（比规范更严，属于【建议】）：

1. **默认不跟随**：第一阶段完全不解析/不打开 backing 或 external data file；含这些引用的镜像直接 `UnsupportedFeature`。
2. **只在显式允许时解析**：上层必须明确启用 `allow_backing=true` 并配置 `BackingPolicy`；不是“文件里有路径就自动打开”。
3. **规范化为受限相对路径**：只允许 UTF-8/ASCII 可打印、长度 <=1023、非空、无控制字符/NUL 的文件名；拒绝绝对路径（POSIX `/...`、Windows 驱动器 `C:`、UNC `\\server\share`、设备路径 `\\.\`）、拒绝 `..` 路径分量、拒绝 `protocol:` 形式（`file:`、`http:`、`nbd:` 等）和 URL 编码绕过。
4. **限定根目录**：以当前镜像所在目录为 root；解析后 canonical path 必须仍位于 root 内；跨平台处理大小写不敏感文件系统（Windows）和路径分隔符 `\`/`/`。
5. **防符号链接/重解析点逃逸**：打开时对每个中间组件和最终文件做 canonicalize/realpath 检查；Windows 上检查 reparse point/symlink；尽量使用“先打开目录句柄/文件句柄再校验”的方式降低 TOCTOU 风险。
6. **显式格式绑定**：overlay 必须记录 `backing_fmt`（`0xe2792aca` 扩展）或由上层强制提供；不要让 backing 格式完全依赖内容探测（QEMU 允许，但不可信输入上风险更高）。
7. **链深度与环路**：限制最大深度（建议默认 16，可配置）；记录已访问 `(canonical_path, file_id)` 检测环路；禁止同一文件反复出现在链中；达到上限返回 `PolicyDenied`。
8. **只读打开**：backing 仅以只读方式打开（与 QEMU `block.c` L6228 一致）；避免通过 overlay 修改 base。
9. **外部数据文件同规则**：external data file 的路径同样执行上述策略；禁止 `qemu-img create` 式覆盖已有文件（QEMU 文档已警告数据丢失）；外部文件必须与元数据一起受控。
10. **错误信息不泄露宿主路径**：对不可信输入返回通用策略错误，不把解析后的绝对路径/存在性暴露给调用方，避免探测宿主文件。

### 6.4 资源耗尽与 DoS 边界

- **分配上限**：`l1_size`（<=32 MiB / 8）、`refcount_table_clusters`（<=8 MiB / C）、`nb_snapshots`（<=65536）、快照表（<=64 MiB）、bitmap 数/目录（<=65535 / <=64 MiB）、backing 名（<=1023）、单条 snapshot extra data（<=1024）。解析前先按 header 计数限制，再分配；不要 `g_new0`（或等价）直接按未校验的 32/64 位计数分配。
- **流式/分页读取**：L1/L2/refcount table 不应无条件一次性读入巨大内存；可按 slice/块读取，或至少保证上限内的分配受控。QEMU 自身也限制 L1/refcount table cache 大小。
- **解压**：压缩读取最多输出 `cluster_size` 字节；输入 `csize` 限制在文件内；拒绝输出超出/输入截断；防止 DEFLATE/zstd 炸弹和无限循环。
- **快照/bitmap 目录**：按条目增量解析，验证剩余空间足够容纳固定头+extra+name+padding；禁止整数溢出导致的越界读。
- **backing 链**：深度/环路/canonical path/文件大小限制；避免递归打开导致栈/句柄耗尽。
- **重复引用/重叠**：refcount 检查与区间检查可以早停（发现 corruption 即可停止后续危险访问）；不要在已判定 corrupt 后继续按不可信 L2 offset 读取数据。
- **超时/大小配额**：上层可配置最大打开/校验时间或最大元数据扫描量；对极端稀疏虚拟盘避免按 guest cluster 逐项扫描全部 L2（可按需读取；`qemu-img check` 本身可能慢，应允许显式离线执行）。

### 6.5 Dirty/Corrupt 与修复策略

| 状态 | 规范要求 | QEMU 行为 | 第一方插件建议 |
| --- | --- | --- | --- |
| Dirty bit = 1 | 访问前应扫描 L1/L2 修复 refcount；不要直接信任 refcount | 只读打开不修复；读写打开自动 `check`（带 `FIX_ERRORS` 与 `FIX_LEAKS`） | 返回 `NeedsRepair`/`Unsupported`；只读元数据探测可以但明确标记 refcount 不可信；**禁止自动修复或清除 dirty**，除非显式离线修复工具 |
| Corrupt bit = 1 | 除恢复一致性外禁止写入 | `BDRV_O_RDWR` 非 check 打开直接拒绝 | 只读拒绝写入；不自动修复；报告 corruption |
| `qemu-img check` 发现 leak（exit 3） | leak 不等于结构损坏 | `-r leaks` 只修复泄漏；`-r all` 可能选择错误修复 | 报告中区分 leak 与 corruption；不自动修复；只读可用性由上层决定 |
| 结构/保留位/对齐/refcount 错误 | 不符合规范 | QEMU 读取/写入可能在某路径报 corruption 或忽略（版本差异） | 在 validator 中全部 fail-closed；不因为 QEMU 5.2 能打开就放行 |
| 未知 incompat feature | 必须打开失败 | QEMU 报 `Unsupported qcow2 feature(s)` | `UnsupportedFeature`，不写入 |
| 未知 compatible feature | 可安全忽略 | QEMU 忽略 | 读取时忽略；若未来重写 header 保留原值；第一阶段新镜像不设置 |
| 未知 autoclear feature | 写前必须清除对应 bit | QEMU 可写打开时清除并写回 header | 第一阶段不写入/不清除；返回 `UnsupportedFeature`（避免在不理解语义时清除） |

补充：QEMU `qemu-img check -r all` 文档原文警告 “with a higher risk of choosing the wrong fix or hiding corruption that has already occurred” — <https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/tools/qemu-img.rst#L330>。第一方插件不应把这种启发式修复当作默认行为。

### 6.6 规范要求 vs QEMU 5.2 vs QEMU master：容易漏掉的差异

1. **L1/L2/refcount reserved bits**：
   - 规范要求这些位为 0（qcow2.txt L522-L545、L474-L476）。
   - QEMU master 的 `check_refcounts_l2`/`check_refcounts_l1`/`check_refcounts` 已显式检查 `L2E_STD_RESERVED_MASK`、`L1E_RESERVED_MASK`、`REFT_RESERVED_MASK`（master `block/qcow2-refcount.c` L1712-L1714、L1926-L1928、L2116-L2118，<https://gitlab.com/qemu-project/qemu/-/blob/master/block/qcow2-refcount.c#L1712>）。
   - QEMU 5.2 对应 `check_refcounts_l2`（<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2-refcount.c#L1598>）没有这些保留位检查。**因此不能把 QEMU 5.2 `qemu-img check` 通过当作完整合规证明**，第一方 validator 必须自己检查规范保留位。
2. **Header padding / header_length 8 的倍数**：规范要求，QEMU 打开路径只检查 `>=104`、`<=cluster_size`（`qcow2.c` L1365-L1374），没有显式检查 8 倍数；插件应强制规范。
3. **AES 密钥位数文档冲突**：见 4.7，以源码/`qemu-img` 文档的 128-bit 为准，不要实现 256-bit。
4. **Bitmap extra data**：规范允许带 `extra_data_compatible` 语义的非零 extra data，但 QEMU 5.2 明确拒绝 non-zero（`qcow2-bitmap.c` L618-L620）；兼容时应按 QEMU 行为保守处理。
5. **Bitmap v2**：规范层面 v2 无 autoclear 字段；QEMU 明确拒绝在 v2 持久化 bitmap，并对已有 v2 bitmap 扩展告警为 inconsistent（`qcow2.c` L332-L348）。第一阶段直接不支持 v2 bitmap。
6. **Compression 名称**：v5.2 文档写 “zlib”，master 文档澄清是 raw DEFLATE 无 zlib header；实现应按 raw DEFLATE（window bits -12 / libqcow 文档也记录为 -12）理解，不能假设有 zlib wrapper。— <https://www.qemu.org/docs/master/interop/qcow2.html>；libqcow 文档 “The compressed data uses a zlib inflate window bits value of -12.”
7. **libqcow 不是规范**：其文档自述是 “working document ... based on available documentation and was enhanced by analyzing test data”，且存在 TODO/位布局简写（例如把 L2 项简化为 62 位 offset + flags、未完整描述 reserved bits/zero/extL2/bitmaps）。适合用于 v1 字段、基本概述和解析样本交叉验证，不应用它覆盖 QEMU 规范。— <https://github.com/libyal/libqcow/blob/main/documentation/QEMU%20Copy-On-Write%20file%20format.asciidoc>（Document information/Summary）

---

## 7. 外部互操作验证方案

### 7.1 验证维度与版本基线

外部验证不是“能打开就算通过”，至少覆盖：

1. **格式识别/信息**：`qemu-img info --output=json`、`qemu-img check`、`qemu-img map --output=json` 与手工 header 字段核对。
2. **数据语义**：空盘读零；写入模式后读回；flush/重开后持久化；v3 zero/discard 语义（第二阶段；但可在参考镜像上验证理解）。
3. **块设备路径**：`qemu-nbd` 暴露为 `/dev/nbdX` 后做 `dd`/文件系统操作，断开后用 `qemu-img check` 复查。
4. **第三方解析**：libguestfs 的 `virt-format` / `guestfish` / `virt-sparsify`；libqcow 的 `qcowinfo`（若发行版有打包，否则从源码构建）。
5. **参考实现对照**：用同机 QEMU 5.2 / 当前版 `qemu-img create` 生成参考镜像，比较 `info`/`map` 结果和 header 语义（不要求字节级布局相同）。
6. **负向/恶意输入**：至少覆盖 magic/version/cluster_bits/header_length 越界、未知 incompat bit、L1/L2 保留位、未对齐/越界 offset、v2 zero 位、refcount 不一致、快照表/bitmap 计数溢出、backing 绝对路径/`..`/protocol/符号链接；验证器与 QEMU 行为差异单独记录。
7. **版本差异**：在 Debian VM 的 QEMU 5.2 与本机 Windows 的 QEMU 10.1（或同系列较新版本）各跑一轮，特别关注 6.6 节中 5.2 未检查的保留位。

说明：本次在 Windows 本机已用 QEMU 10.1 做了 `qemu-img create/info/check/map` 的参考镜像冒烟测试（见 2.4 节）；第一方插件实现后，应按下面命令在 Debian QEMU 5.2 VM 与 Windows 上重新执行完整矩阵。当前报告不声称已经在 Debian 5.2 VM 上执行了插件测试。

### 7.2 Debian VM（QEMU 5.2）验证步骤

以下命令假设测试镜像由第一方插件生成到 `$IMG`（建议先用 256 MiB 以方便创建 ext4），并在临时目录执行；所有破坏性测试都在副本上进行。

```bash
# 0) 记录版本与环境
qemu-img --version
qemu-img --help | sed -n '1,40p'
uname -a
lsb_release -a 2>/dev/null || cat /etc/os-release

# 1) header / 元数据检查
qemu-img info --output=json "$IMG"
qemu-img check --output=json "$IMG"        # 期望 exit 0
qemu-img map --output=json "$IMG"          # 空盘应无非零数据段
qemu-img measure -O qcow2 --size 256M      # 参考：QEMU 估算所需空间

# 2) 零读取与写入/读回
qemu-io -f qcow2 -c 'read -v 0 512' "$IMG" # 期望全 00
qemu-io -f qcow2 -c 'write -P 0x5a 0 4096' \
        -c 'read -P 0x5a 0 4096' \
        -c 'flush' "$IMG"
qemu-img check --output=json "$IMG"        # 写入后仍 clean
qemu-io -f qcow2 -c 'read -P 0x5a 0 4096' "$IMG"

# 3) 与同大小全零 raw 镜像比较，并做格式往返
truncate -s 256M zero.raw                  # 稀疏全零文件
qemu-img compare -f qcow2 -F raw "$IMG" zero.raw
qemu-img convert -O raw "$IMG" out.raw
cmp out.raw zero.raw
qemu-img convert -O qcow2 -o compat=1.1 out.raw roundtrip-v3.qcow2
qemu-img compare "$IMG" roundtrip-v3.qcow2
qemu-img check --output=json roundtrip-v3.qcow2

# 4) 对 v2 最小镜像重复 1-3（将 compat 改为 0.10 对比）
qemu-img convert -O qcow2 -o compat=0.10 out.raw roundtrip-v2.qcow2
qemu-img check --output=json roundtrip-v2.qcow2
qemu-img info --output=json roundtrip-v2.qcow2

# 5) qemu-nbd 块设备路径（需要 root 和 nbd 模块；不要在已挂载时断开）
sudo modprobe nbd max_part=16
sudo qemu-nbd --format=qcow2 --connect=/dev/nbd0 "$IMG"
sudo blockdev --getsize64 /dev/nbd0        # 应等于 256 MiB
sudo dd if=/dev/zero of=/dev/nbd0 bs=1M count=1 conv=fsync
sudo blockdev --flushbufs /dev/nbd0
sudo qemu-nbd --disconnect /dev/nbd0
qemu-img check --output=json "$IMG"        # 应仍 clean

# 6) v3 zero/discard 参考行为（QEMU 5.2；用于理解语义，后续阶段纳入插件写路径）
qemu-io -f qcow2 -c 'discard 0 65536' -c 'read -v 0 512' "$IMG"
qemu-io -f qcow2 -c 'write -z 65536 65536' -c 'read -v 65536 512' "$IMG"
qemu-img check --output=json "$IMG"

# 7) libguestfs：在镜像副本中创建文件系统并读回
cp "$IMG" guestfs.qcow2
virt-format --format=qcow2 -a guestfs.qcow2 --filesystem=ext4 --partition=mbr
guestfish --ro --format=qcow2 -a guestfs.qcow2 -m /dev/sda1 ls /
virt-filesystems --long -h --all -a guestfs.qcow2
virt-sparsify --compress --convert qcow2 guestfs.qcow2 sparse.qcow2
qemu-img check --output=json sparse.qcow2

# 8) libqcow：若系统有 libqcow-utils 则直接运行；否则从 libqcow 源码构建
command -v qcowinfo && qcowinfo --help
qcowinfo "$IMG" || true
# 也可用 pyqcow（若安装）做只读打开/信息查询；libqcow 是只读解析库，不用于写入验证
```

对上述命令的验收判据：

- `qemu-img info` 返回的 `virtual-size`、`cluster-size`、`compat`（0.10 vs 1.1）、`format-specific.data` 与插件创建参数一致；空盘 `dirty-flag=false`、`corrupt=false`，没有 unexpected bitmaps/snapshots/backing。
- `qemu-img check` 对所有 golden 镜像 exit code 0，JSON 中无 corruption/leak；`qemu-img map` 空盘不产生实际 data 段（或仅零/未分配）。
- `qemu-io` 写后读回模式一致，flush/disconnect 后重开仍可读；写入后 `qemu-img check` 仍 clean。
- `qemu-nbd` 下 `blockdev --getsize64` 与 header 虚拟大小一致；写入 1 MiB 后断开，`qemu-img check` 无 corruption（可能新增已分配 cluster，属正常）。
- libguestfs `virt-format` 能成功把空 qcow2 分区/格式化，`guestfish` 能列根目录；`virt-sparsify` 输出 qcow2 可被 QEMU 检查且可 `qemu-img compare`（注意稀疏化后的内容一致性按工具说明）。
- libqcow `qcowinfo` 能识别 magic/version/cluster size/virtual size 并退出成功（若其版本支持对应 v3 字段；v2 基本字段应可识别）。
- v3 zero/discard 的参考命令验证 QEMU 5.2 行为；插件第一阶段不要求实现这些写语义，但校验器应能识别对应 L2 descriptor。

### 7.3 Windows 验证步骤

Windows 上没有 Linux 的 `/dev/nbdX` 路径，主要使用 `qemu-img.exe`、`qemu-io.exe` 以及可选的 libqcow/Windows 构建（libqcow 仓库含 msvscpp/Windows 构建工程）。在 PowerShell 中：

```powershell
$QEMU = "C:\Program Files\qemu"   # 或本机 QEMU 安装目录；本次环境为 C:\opt\qemu
$IMG  = ".\out-v3.qcow2"

& "$QEMU\qemu-img.exe" --version
& "$QEMU\qemu-img.exe" info --output=json $IMG
& "$QEMU\qemu-img.exe" check --output=json $IMG
& "$QEMU\qemu-img.exe" map --output=json $IMG

& "$QEMU\qemu-io.exe" -f qcow2 -c "read -v 0 512" $IMG
& "$QEMU\qemu-io.exe" -f qcow2 -c "write -P 0x5a 0 4096" `
                         -c "read -P 0x5a 0 4096" `
                         -c "flush" $IMG
& "$QEMU\qemu-img.exe" check --output=json $IMG

# 与全零 raw 对比与往返
& "$QEMU\qemu-img.exe" convert -O raw $IMG out.raw
& "$QEMU\qemu-img.exe" convert -O qcow2 -o compat=1.1 out.raw roundtrip.qcow2
& "$QEMU\qemu-img.exe" compare $IMG roundtrip.qcow2
& "$QEMU\qemu-img.exe" convert -O qcow2 -o compat=0.10 out.raw roundtrip-v2.qcow2
& "$QEMU\qemu-img.exe" check --output=json roundtrip-v2.qcow2
certutil -hashfile out.raw SHA256

# backing 路径安全（负向）：在临时目录放一个合法 raw、一个越界目标路径，
# 确认第一方插件拒绝绝对路径/驱动器路径/UNC/包含 .. 的路径，不静默打开。
```

Windows 注意事项：

- 本地 QEMU 10.1 在 Windows 上实测 `qemu-img create -f qcow2 -o preallocation=full` 报 `Unsupported preallocation mode 'full'`；这是宿主平台 preallocation 支持差异，不是 qcow2 文件格式错误。第一阶段只做 `preallocation=off`，可绕开该差异。
- 用 `certutil`/PowerShell `Get-FileHash` 验证 `convert -O raw` 输出与全零 raw 一致。
- 若要验证 libqcow，可在 Windows 用其 Visual Studio 工程构建 `qcowinfo`，或在 WSL/Debian VM 中验证；libqcow 只读，不能替代 QEMU 写路径检查。
- Windows 路径测试必须覆盖 `C:\...`、`\\server\share\...`、`\\?\...`、目录 junction/symlink 和大小写不敏感匹配；第一方 `BackingPolicy` 必须全部拒绝或限制在 canonical root 内。

### 7.4 负向/恶意样本测试矩阵

对每个用例保留原件，在副本上注入单点变化，分别运行第一方 validator、QEMU 5.2 `qemu-img check`、QEMU 10.1 `qemu-img check`，记录：

| 用例 | 注入方式（在合法最小镜像副本上） | 第一方期望 | QEMU 期望/注意 |
| --- | --- | --- | --- |
| 错误 magic | 改 byte 0 | `CorruptMetadata` | 报 not qcow2 |
| version=1 | 改 version=1 | `UnsupportedVersion("qcow-v1")` | `qcow2` 驱动不支持；旧 `qcow` 驱动可读（另行测试） |
| version=4 | 改 version=4 | `UnsupportedVersion` | 报 Unsupported version |
| cluster_bits=8 / 22 | 改 cluster_bits | `CorruptMetadata` | QEMU 报 Unsupported cluster size |
| `header_length=103` / 非 8 倍数 / >cluster_size | 改 header_length（并保持字段位置） | `CorruptMetadata` | 5.2 只拒绝 `<104`/`>cluster`；8 倍数需插件自己查 |
| 未知 incompat bit | 置 bit 10 | `UnsupportedFeature` | QEMU 报 Unsupported feature；若文件名 feature table 有名称会显示名称 |
| dirty bit / corrupt bit | 置 bit 0/1 | `NeedsRepair`/`Corrupt`，禁止写 | 5.2 对 corrupt 拒读写；dirty 读写打开自动修复（需在副本验证） |
| v2 镜像写入 zero L2 项 | 改一个 L2 项 bit0 | `CorruptMetadata` | 读取/check 报 zero cluster in pre-v3（若走该路径） |
| L1/L2 未对齐 offset | 改低 9 位 | `CorruptMetadata` | QEMU 读取/check 报 unaligned/corrupt |
| L1/L2 reserved bit | 置 bit 1 或 bit 56 | `CorruptMetadata` | 5.2 check 可能漏报（见 6.6）；master/10.1 应报 reserved bits |
| refcount 偏小/偏大 | 改 refcount block 某 entry | `CorruptMetadata`/`Leak` | `qemu-img check` exit 2/3；不要用 `-r all` 在原件上验证 |
| snapshot 表越界/extra>1024 | 改 header/条目计数 | `UnsupportedFeature`/`CorruptMetadata` | QEMU 5.2 报 snapshot table too big / extra metadata too much |
| v2 bitmap 扩展 | 在 v2 上添加 bitmaps 扩展/autoclear 无字段 | `UnsupportedFeature("bitmaps")` | QEMU 拒绝持久化，并对已有 v2 bitmap 告警 inconsistent |
| backing 绝对路径/`..`/protocol/符号链接 | 构造带有该名字的合法 header（不实际解析） | `UnsupportedFeature`（第一阶段）/`PolicyDenied`（后续） | QEMU 可能接受并尝试打开，说明为什么不能照搬其策略 |
| 压缩 descriptor 越界 | 构造 `bit62=1`、`coffset+csize > file_size` | `UnsupportedFeature`（第一阶段）或 `CorruptMetadata` | QEMU 5.2 解压/读取可能失败；master/插件应拒绝越界 |
| 超大虚拟盘/表计数 | 改 `size`/`l1_size`/`nb_snapshots` 至边界外 | `UnsupportedFeature`/`Corrupt` 且不大量分配 | 观察 QEMU 是否报 too large/too big；监控内存峰值 |

**关键提示**：外部验证只能证明“在这些 QEMU/第三方版本上行为符合预期”，不能替代第一方 validator 对规范保留位、路径策略和资源上限的检查。QEMU 5.2 的 `qemu-img check` 与 master/10.1 的差异（6.6）本身就是一个必须记录的测试结果。

---

## 8. 分阶段支持范围与明确不支持项

### 8.1 第一阶段（Phase 1）必须支持

**定位**：第一方 `mkfs` 插件的最小可用、可安全实现闭环：**生成 standalone 空白 QCOW2 镜像 + 识别/校验同一 profile 的镜像**。如果统一插件接口要求暴露数据读写，第一阶段也只暴露“探测/只读校验”，完整数据面/写路径放在 Phase 2。

#### 8.1.1 Phase 1 profile

| 项目 | 必须支持 | 说明 |
| --- | --- | --- |
| 版本 | **v3 默认；v2 显式可选** | v3 是 QEMU 1.1+ 默认（`compat=1.1`）；v2 作为 `compat=0.10` 兼容输出，但只允许最小特性集。v1 拒绝 |
| 镜像类型 | standalone 空白盘（无 backing） | `backing_file_offset=0`、`backing_file_size=0`；无 external data |
| 虚拟大小 | >0、512 字节倍数、不超过派生上限 | 不做静默 round-up；0 和非 512 对齐拒绝 |
| cluster size | 512 B–2 MiB 的所有 2 的幂，默认 64 KiB | 共 13 档：512 B、1/2/4/8/16/32/64/128/256/512 KiB、1/2 MiB；校验 `l1_size*8 <= 32 MiB`、refcount table <= 8 MiB |
| refcount | 仅 16-bit（`refcount_order=4`） | v2 隐式 4；v3 显式写 4；其他宽度拒绝（`UnsupportedFeature`） |
| L1/L2 | 普通 8 字节 L2 项；L1 全 0；不分配 L2/data | 空盘无 L2 表；读取时所有 guest cluster 读 0（无 backing） |
| refcount 布局 | 自洽覆盖 header/refcount table/refcount blocks/L1 | 按 3.5 的固定点规划；所有已分配元数据 cluster refcount=1；不分配数据 cluster |
| header 字段 | magic/version/cluster_bits/size/crypt=0/l1_size/l1_offset/refcount_table_offset/refcount_table_clusters/nb_snapshots=0/snapshots_offset=0；v3 三个 feature mask=0、refcount_order=4、header_length=112、compression_type=0、padding 0；v2 72 B | 不写 feature name table；显式写 END 扩展；其余字节清零 |
| 扩展 | 只写 END；解析时可跳过/保留未知扩展（不赋予语义） | 不写 backing format/bitmaps/crypto/data file 扩展 |
| 校验/探测 | 能识别 v2/v3、解析 header/扩展、校验本 profile 的 L1/L2/refcount/边界/对齐/保留位/重叠；能区分 Unsupported 与 Corrupt | 含 backing/snapshot/bitmap/compression/encryption/extL2/external data/lazy/dirty/corrupt 的镜像必须被明确拒绝或只读标记，不进入写路径 |
| 写入安全 | 拒绝覆盖已有文件（除非显式确认）；临时文件 + fsync + 原子 rename；header 最后写 | 工程建议，不是格式规范要求 |
| preallocation | 仅 `off` | 不实现 metadata/falloc/full |

**Phase 1 明确不支持（must NOT support / 直接拒绝或返回 Unsupported）**：

- QCOW v1（旧 `qcow`，version=1）；任何 version 4/未知版本。
- backing file 的创建、解析、自动打开/链遍历；external snapshot。
- 客户数据读写、COW、cluster allocator 写路径（如果接口具备数据面，则 Phase 1 不启用）。
- zero cluster 写入、discard、trim、unmap、host hole punching、compact/紧凑化写操作。
- resize/truncate（扩容/缩容）、preallocation metadata/falloc/full。
- 内部快照（含 VM state 快照）、snapshot table 写入/恢复/删除。
- persistent dirty bitmaps（读/写均不支持；v2 更不支持）。
- 压缩 cluster（deflate/zlib 和 zstd 均不支持；包括读压缩数据）。
- 加密（AES-CBC 与 LUKS 均不支持）。
- lazy refcounts；dirty bit/corrupt bit 自动修复；任何 `qemu-img check -r` 式修复。
- extended L2（子 cluster）；external data file / `data_file_raw`。
- 宽 refcount（1/2/4/8/32/64 bit）；`refcount_order != 4`。
- 非 2 的幂 cluster、<512 B 或 >2 MiB cluster。
- 宿主文件系统 `nocow`、btrfs NOCOW、镜像锁/并发写语义。
- 未知 incompat feature 的忽略/降级；未知 autoclear feature 的自动清除。
- 任何由 QEMU block job（stream/commit/mirror/backup）或 live snapshot 完成的操作；这些是 QEMU 层操作，不是 mkfs 插件职责。

### 8.2 后续阶段建议

| 阶段 | 能力 | 关键前置/边界 |
| --- | --- | --- |
| **Phase 2：数据面与 COW** | 客户数据读写、cluster 分配与 refcount 更新、部分写 COW、L2 分配、回读/校验；支持 v2/v3 基础 profile；支持 `preallocation=metadata`、resize（带限制）、zero/discard（v3，v2 按 QEMU 限制）；`qemu-img convert`/`virt-sparsify` 等外部 compact 流程 | 必须先有可靠 `ClusterAllocator`、`CowWriter`、L1/L2/refcount 事务顺序、写前 overlap 检查；backing 链与 external snapshot 可在本阶段后段加入，且必须先落地 `BackingPolicy` |
| **Phase 2.5：Backing/外部快照** | 只读读取 backing chain；创建 overlay（backing + backing_fmt + 严格路径策略）；外部快照工作流；可选离线 rebase/commit 等价功能 | 默认不跟随；canonical path/深度/环路/只读打开；禁止 `..`/绝对/protocol/UNC；BackingResolver 与格式模型分离 |
| **Phase 3：内部快照** | snapshot table 创建/读取/恢复/删除；共享 refcount 与 COW；disk-only 快照的完整校验与修复提示；谨慎处理 v2/v3 差异 | VM state 快照默认不在第一方 mkfs 范围；如要实现需完全兼容 QEMU VM state 布局与生命周期，风险高，建议单独评估 |
| **Phase 4：Bitmaps 与压缩** | v3 persistent dirty bitmaps（先只读校验，后读写）；deflate/zlib 压缩的只读（严格解压上限/边界），再评估压缩写；之后评估 zstd | bitmaps 涉及 autoclear、resize/快照交互、工具兼容；压缩涉及解压炸弹、只读/重写语义、压缩偏移 56-bit 上限；zstd 还需依赖库和 v3-only 约束 |
| **Phase 5：高级/可选特性** | extended L2（先只读后写）、external data file（严格路径/1:1 语义）、lazy refcounts（需崩溃恢复设计）、更宽 refcount（1–64 bit） | 每一项都增加大量组合校验；若产品没有明确需求，可长期不实现。extL2 与 external data 不应默认启用 |
| **明确不纳入/仅外部处理** | QCOW v1（提供识别/提示转换）；AES-CBC 旧加密（安全原因，推荐迁移到 raw LUKS/外部加密）；插件内 LUKS 密钥管理（优先外部 dm-crypt/LUKS 或复用成熟库）；自动修复任意损坏镜像；VM state 内容生成；QEMU live block jobs；宿主 FS `nocow` | 这些要么属于旧/不安全格式，要么属于 QEMU 管理层/宿主层，不应污染第一方 mkfs 格式边界 |

### 8.3 为什么第一阶段选择“v3 默认 + v2 显式最小支持”

- **v3 默认**：QEMU 默认 `compat=1.1` 已超过 10 年（QEMU 1.1 起），QEMU 5.2 和当前版本都以 v3 为默认；v3 才支持 zero clusters、独立 refcount 宽度、bitmaps、extL2 等演进方向。若默认输出 v2，会在未来引入不必要迁移成本。依据：qemu-img.rst L774-L779。
- **v2 显式支持**：在最小 profile 下，v2 与 v3 共用 header 前半、L1/L2、refcount table/block 的基本结构，只是 header 长度/隐式 refcount 宽度/无 feature 字段；实现风险低，且可覆盖仍要求 `compat=0.10` 的旧环境。Phase 1 绝不把 v3 特性（zero、lazy、bitmaps、extL2、zstd、external data）写入 v2。
- **暂不做 backing/COW**：QCOW2 的 backing 语义要求同时解决路径安全、链解析、COW、部分写、refcount 共享；在 mkfs 插件第一阶段把“空盘”和“引用外部文件”混在一起，会把安全边界扩大到宿主文件系统。分阶段能先交付可验证的最小格式闭环。

---

## 9. 摘要与推荐实现范围

### 9.1 核心结论摘要

1. **QCOW2 的事实规范是 QEMU `docs/interop/qcow2.txt`/`qcow2.rst`，不是 libqcow 文档**；QEMU 5.2 与 master 在保留位检查、文档措辞（AES 位数、deflate/zlib）上存在差异。libqcow 是只读社区实现/工作文档，适合交叉验证，不能覆盖 QEMU 规范。
2. **v1 是旧的独立 `qcow` 格式**：48 B header、无 refcount/内部快照、外部 backing 覆盖层；`qcow2` 驱动只接受 version 2/3。第一方 qcow2 插件应明确拒绝 v1，并提示转换。
3. **v2 是 72 B header、16-bit refcount、无 feature 字段、无 zero cluster 的基础兼容格式**；v3 增加 feature masks、可配置 refcount 宽度、zero cluster、lazy refcounts、bitmaps、compression type/zstd、extended L2、external data file、LUKS 扩展指针等。
4. **header 字段/偏移、L1/L2/reference 位布局、refcount 两级结构、backing 名/format 扩展、header extensions、snapshot table、bitmap 结构均由规范精确定义**；实现必须严格大端、边界检查、cluster 对齐和保留位检查。
5. **关键硬边界**：cluster 最小 512 B，QEMU 最大 2 MiB（extL2 最小 16 KiB）；QEMU L1 表最大 32 MiB、refcount table 最大 8 MiB；普通 host cluster 偏移 <2^56（64 PiB）；2 MiB cluster 的压缩偏移仅 49 位（512 TiB）；虚拟大小必须是 512 字节倍数（QEMU 创建/截断语义），且不同 cluster 大小对应不同最大虚拟容量（512 B→128 GiB，64 KiB→2 PiB，2 MiB→2 EiB）。
6. **COW 由 refcount >=2 触发**；COPIED 位只是活动表/refcount==1 的优化提示，不能作为读取权威。backing 的未分配 cluster 回退到 backing，无 backing 或越界读 0；且部分写必须保留未写区域的旧数据（含 backing）。
7. **zero/discard/compact**：v3 可用 zero cluster 标志/zero 子 cluster；v2 有 backing 时 discard/zero 会暴露 backing 旧数据，QEMU 会拒绝；QCOW2 没有独立的 `compact` 格式功能，紧凑化是 `qemu-img convert`、`virt-sparsify`、discard/trim 等工具链操作。
8. **内部快照 = 切换 L1 + refcount 共享 + COW**；外部快照 = backing chain overlay。VM state 对磁盘格式是 opaque 的，不建议第一方 mkfs 生成。
9. **bitmaps 实际是 v3-only**：QEMU 明确拒绝在 v2 持久化 bitmap；依赖 autoclear bit 0，目录/表/数据、flags、粒度、resize/快照交互复杂，且 QEMU 5.2 对 extra data 比规范更严格。
10. **压缩/加密高风险低收益**：压缩涉及 56-bit 偏移上限、共享尾扇区、解压炸弹和只读重写语义；旧 AES-CBC 已被 QEMU 判定不安全（且规范 “256 bit” 是文档错误，实现为 AES-128-CBC），LUKS 需要完整密码学栈。第一阶段都应明确拒绝。
11. **不可信镜像的安全边界**：未知 incompat 必拒绝；未知 autoclear 写前必须清除（第一方第一阶段不写）；未知 compatible 可忽略；dirty 不可信 refcount、corrupt 禁止写；QEMU 的 backing 解析允许相对/绝对/protocol，第一方必须用更严格的相对同目录/无 `..`/无绝对/无 protocol/防符号链接逃逸策略，且第一阶段完全不跟随 backing。
12. **对外验证必须跨版本**：QEMU 5.2 的 `qemu-img check` 不一定检查 L1/L2/refcount 保留位，master/10.1 才补上；因此需要第一方 validator + QEMU 5.2 + 当前 QEMU + libguestfs/libqcow 组合验证，并记录版本差异。

### 9.2 推荐实现范围（最终结论）

**建议第一方 mkfs 插件第一阶段的范围为 `qcow2-minimal-v2` + `qcow2-minimal-v3` 的创建与只读校验**，具体为一个明确的支持 profile，而不是“支持 QCOW2 全部特性”：

- **产出格式**：standalone 空白镜像；v3 默认（header_length=112，compression_type=0，三个 feature mask=0，refcount_order=4，显式 END）；v2 仅显式请求（72 B header，隐式 16-bit refcount，显式 END）；无 backing、无 snapshot、无 bitmap、无 compression、无 encryption、无 extL2、无 external data、无 lazy/dirty/corrupt 标志。
- **几何与容量**：cluster 为 512 B–2 MiB 的 2 的幂（默认 64 KiB）；virtual size 为 >0 且 512 倍数，受 `l1_size*8 <= 32 MiB`、`refcount_table_bytes <= 8 MiB`、host offset `<2^56`、signed int64 上限约束；用 checked arithmetic 防止所有乘法/加法溢出。
- **元数据**：header + END 扩展 + 自覆盖的 refcount table/refcount blocks + 全零 L1；不分配 L2/data；所有已分配元数据 cluster refcount=1；文件完整为零填充的 cluster 边界长度；生成后通过自身 validator 与 QEMU `qemu-img check` 双重验证。
- **安全边界**：拒绝覆盖已有文件（默认）；拒绝未知/不支持 feature；拒绝 backing 引用且不解析路径；不自动修复 dirty/corrupt；不读取压缩/加密/bitmap/snapshot 数据；对任何计数/偏移先做上限和 checked 检查，避免资源耗尽。
- **验证配套**：按第 7 节在 Debian QEMU 5.2 VM、Windows QEMU（5.2/10.1）以及 libguestfs/libqcow 上跑互操作矩阵；额外跑负向/恶意样本矩阵，记录 5.2 与 10.1 的 check 差异。

**后续顺序建议**：Phase 2（数据写/COW/分配器/zero/discard/resize/preallocation + 严格策略的 backing/external snapshot）→ Phase 3（disk-only 内部快照，VM state 单独评估）→ Phase 4（v3 persistent bitmaps；deflate 压缩只读/写再 zstd）→ Phase 5（extL2、external data、lazy refcounts、宽 refcount 等按需求可选）。

**明确不建议任何阶段默认纳入的能力**：QCOW v1、旧 AES-CBC 加密、插件内自建 LUKS 密钥管理/密码学、自动修复任意损坏镜像、自动跟随不可信 backing/external data 路径、VM state 内容生成、QEMU live block jobs（stream/commit/mirror/backup）以及宿主文件系统 `nocow`。这些应由独立格式/外部 LUKS/dm-crypt、离线恢复工具、QEMU 管理层或宿主文件系统处理。

---

## 10. 参考来源与引用位置

以下列出本文主要引用的 URL 与定位。文中已在关键结论旁给出对应链接；本清单便于离线核对与版本追踪。

### 10.1 QEMU 5.2.0 规范与文档

- QCOW2 规范（`docs/interop/qcow2.txt`）：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/qcow2.txt>
  - 总览/大端：L3-L9；header：L13-L185；feature bits：L95-L172；extensions：L234-L266；feature name table：L280-L298；bitmaps：L300-L323、L744-L882；refcount：L430-L483；L1/L2：L490-L592；extL2：L599-L649；snapshots：L651-L719。
- `qemu-img` 文档（`docs/tools/qemu-img.rst`）：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/tools/qemu-img.rst>
  - warning：L15；check/repair：L323-L352；convert/compression：L419-L426；create/backing：L465-L481；resize：L719-L737；qcow2 选项：L760-L865；其他格式/qcow1：L870-L878。
- Live block operations：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/docs/interop/live-block-operations.rst>
  - backing chain/overlay：L32-L68；delta 语义：L228；stream/commit：L231-L460。

### 10.2 QEMU 5.2.0 源码

- `block/qcow2.h`：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.h>
  - 常量/限制：L37-L130；header 结构：L154-L202；feature 位：L254-L289；offset mask/l2 类型/辅助函数：L590-L795。
- `block/qcow2.c`：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2.c>
  - 扩展解析：L195-L430；validate_compression_type：L1256-L1290；open 校验：L1300-L1730；dirty 自动修复：L1810-L1827；header 更新与 feature table：L2786-L3035；create：L3367-L3700；zero/discard：L3893-L3975；resize：L4128-L4310；compressed read：L4634-L4670；downgrade：L5217-L5273。
- `block/qcow2-cluster.c`：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2-cluster.c>
  - L1/L2 读取/v2 zero 检查：L580-L700；COW 读/写/perform_cow：L491-L1005；calculate_l2_meta：L1135-L1310；cluster_needs_new_alloc：L1309-L1335；discard/zero/subcluster：L1880-L2135；extended L2 展开：L2135-L2340。
- `block/qcow2-refcount.c`：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2-refcount.c>
  - refcount 读取/更新：L228-L480；check_refcounts：L2530-L2660；overlap 检查：L2670-L2845；check_refcounts_l2/l1：L1598-L1870；calculate/compare：L2100-L2260。
- `block/qcow2-snapshot.c`：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2-snapshot.c>
  - 快照读取校验：L79-L260；写入：L268-L425。
- `block/qcow2-bitmap.c`：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow2-bitmap.c>
  - 约束/flags/table mask：L38-L61；check_dir_entry/bitmap_list_load：L450-L645；v3-only 持久化：L1712-L1760。
- `block/qcow.c`（旧 QCOW v1）：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block/qcow.c>
  - header/魔数：L47-L66；open 校验：L143-L176；L1 大小检查：L236-L255；create：L851-L900。
- `block.c`（backing 路径解析）：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/block.c>
  - `path_combine` / backing 解析：L161-L190、L318-L363；注释与只读打开：L5642-L5645、L6228-L6240。
- `crypto/block-qcow.c`（旧 AES 实现）：<https://gitlab.com/qemu-project/qemu/-/blob/v5.2.0/crypto/block-qcow.c>
  - 16 字节 key、AES_128、plain64：L52-L84。

### 10.3 QEMU 官方最新文档与 master 源码

- QCOW2 规范（渲染版）：<https://www.qemu.org/docs/master/interop/qcow2.html>
- `qemu-img`（渲染版）：<https://www.qemu.org/docs/master/tools/qemu-img.html>
- `qemu-nbd`（渲染版）：<https://www.qemu.org/docs/master/tools/qemu-nbd.html>
- QEMU block drivers reference：<https://www.qemu.org/docs/master/system/qemu-block-drivers.html>
- Live block operations（渲染版）：<https://www.qemu.org/docs/master/interop/live-block-operations.html>
- master `block/qcow2-refcount.c`（新增保留位检查）：<https://gitlab.com/qemu-project/qemu/-/blob/master/block/qcow2-refcount.c>
  - L2 reserved bits：L1712-L1718；L1 reserved bits：L1926-L1947；refcount table reserved/对齐：L2110-L2130。
- master `block/qcow2.h`（reserved mask）：<https://gitlab.com/qemu-project/qemu/-/blob/master/block/qcow2.h>（L595-L602）
- master `block/qcow2.c`：<https://gitlab.com/qemu-project/qemu/-/blob/master/block/qcow2.c>
- master `block/qcow2-bitmap.c`：<https://gitlab.com/qemu-project/qemu/-/blob/master/block/qcow2-bitmap.c>

### 10.4 社区实现、文档与工具

- libqcow 仓库：<https://github.com/libyal/libqcow>
- libqcow QCOW 文档（非规范工作文档）：<https://github.com/libyal/libqcow/blob/main/documentation/QEMU%20Copy-On-Write%20file%20format.asciidoc>
  - 概述/版本：Overview 节；v1 header：3.1 节；v2 header：3.2 节；v3 header/feature bits：3.3–3.8 节；文件扩展：3.9 节；L1/L2/压缩：4 节；快照：5 节；AES/压缩说明：2 节。
- libqcow `qcowinfo` 源码：<https://github.com/libyal/libqcow/blob/main/qcowtools/qcowinfo.c>
- libqcow `qcowmount` 源码：<https://github.com/libyal/libqcow/blob/main/qcowtools/qcowmount.c>
- libguestfs `virt-sparsify`：<https://libguestfs.org/virt-sparsify.1.html>
- libguestfs `virt-format`：<https://libguestfs.org/virt-format.1.html>
- libguestfs `guestfish`：<https://libguestfs.org/guestfish.1.html>

### 10.5 本地实测（非规范）

- 执行环境：Windows，`qemu-img version 10.1.0 (v10.1.0-12094-g5fa1466eb8-dirty)`；测试目录为临时目录，未修改仓库中的其他文件。
- 参考命令：`qemu-img create -f qcow2 [-o compat=0.10] [-o cluster_size=...] [-o extended_l2=on] [-o lazy_refcounts=on] [-o preallocation=metadata] ...`、`qemu-img check`、`qemu-img info --output=json`、`qemu-img map --output=json`、`qemu-img bitmap --add`、`qemu-img snapshot -c`。
- 结果摘要：QEMU 10.1 的默认 v3/v2、512 B/2 MiB cluster、extL2 16 KiB、lazy refcounts 镜像均通过 `qemu-img check`；v2 上添加 persistent bitmap 返回 “Cannot store dirty bitmaps in qcow2 v2 files”；`qemu-img create` 将 1/511/513 字节请求向上取整为 512/512/1024，请求 0 字节得到 0 大小镜像；Windows 下 `preallocation=full` 报 Unsupported preallocation mode。以上均为【实现】行为，具体版本/平台可能不同。

---

**（报告完）**



