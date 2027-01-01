# QCOW2 插件

格式范围与外部实现调研见 [QCOW2 格式调研](./qcow2-research.md)。

## 1. 定位

`yumedisk-img.qcow2` 是 `mkfs` 的第一方格式插件，在 Windows 上产出 `yumedisk-img.qcow2.dll`，在 Linux 上产出 `yumedisk-img.qcow2.so`。

- 插件声明 `.qcow2` 扩展名，供 `--format qcow2` 和 `AUTO` 使用
- 插件自己打开、读写、刷盘和关闭 QCOW2 宿主文件
- 对上只暴露公开 `img_instance` 与其嵌入 `byteio`，不把 QCOW2 header、L1/L2、refcount 或 `FILE*` 交给 `mkfs`
- 插件源码在 `mkfs/formats/qcow2/`；文件操作复用 `mkfs/formats/common/`
- 当前只实现 **QCOW2 v3（compat=1.1）**：standalone 基础盘以及带 backing 链的外部快照 overlay（父盘支持 v3 QCOW2 多级链与 raw 数据文件）；v2 和旧 QCOW v1 返回 `UNSUPPORTED`
- 公开打开通过 `img_open_result.image_state` 上报状态：无 `SAFE_REPAIR` 检测到可修复的泄漏/过度引用返回 `LAYOUT_ERROR + REPAIRABLE`（不写盘），只读 `SAFE_REPAIR` 返回 `UNSUPPORTED + REPAIRABLE`，可写 `SAFE_REPAIR` 执行受限 refcount 修复并返回 `OK + CLEAN`（见 2.9），等价于 `qemu-img check -r leaks` 对 over-reference 的处理
- 格式专项选项、范围 discard 和内部 overlay 创建选项通过插件内部 `api.h`（`open_options`、`open_with_options`、`discard_range`）暴露，不进入公开 SDK

## 2. 当前范围（阶段 3）

### 2.1 创建

- 公开 `open` 默认创建 standalone 动态 v3 基础盘：无 backing、无 feature、无快照、无 bitmap、无压缩、无加密；内部选项可创建带 backing 的 overlay（见 2.8）
- 默认 cluster 64 KiB；内部选项 `open_options.cluster_size` 可选 512 B–2 MiB 的 2 的幂（`0` 表示默认值）；非法值、结构大小不匹配返回 `INVALID_ARGUMENT`
- 虚拟容量必须大于 0 且为 512 字节的整数倍，不做静默向上取整；超出派生容量上限返回 `INVALID_ARGUMENT`
- Header 固定 112 字节、大端：
  - `magic="QFI\xfb"`、`version=3`、`crypt_method=0`
  - `incompatible_features=compatible_features=autoclear_features=0`
  - `refcount_order=4`（16-bit refcount）、`header_length=112`、`compression_type=0`、7 字节 padding 为 0
  - `backing_file_offset=backing_file_size=0`、`nb_snapshots=snapshots_offset=0`
  - header 之后紧跟显式 END 扩展（type=0、length=0）
- 初始布局由固定点计算：`N = 1 + T + B + l1_clusters`，其中 `B = ceil(N / E)`、`T = ceil(B / P)`，`E = cluster_size / 2`、`P = cluster_size / 8`；校验 L1 表不超过 32 MiB、refcount table 不超过 8 MiB、所有 host 偏移低于 2^56 且文件大小不超过 `INT64_MAX`
- 布局固定为：cluster 0 = header；clusters `1..T` = refcount table；后续 `B` 个 cluster = refcount blocks；其余到 `N-1` = 全零 L1 表；宿主文件长度为 `N * cluster_size`
- 不分配 L2 和数据 cluster；所有 `0..N-1` 元数据 cluster 的 refcount 为 1，其余为 0；refcount table 仅指向已分配的 refcount blocks；L1 全零
- 写入顺序为先写 refcount blocks、refcount table，最后写 header + END 并执行持久化屏障
- 创建使用公共文件打开策略：`MUST_CREATE` 排他创建，已存在返回 `ALREADY_EXISTS` 且不改动原文件；`ALLOW_CREATE` 遇到非空已有镜像按已有镜像打开，不检查创建参数；空文件可被初始化
- 创建失败时仅清理本次新建的文件；预存在的空文件恢复为 0 字节，预存在的非空文件不会被截断或删除
- 512 字节扇区；`sector_size` 非 0 且非 512 返回 `UNSUPPORTED`，不创建或修改文件

### 2.2 打开与校验

打开已有镜像时严格校验 header、扩展、feature mask、L1/L2、refcount table/block、cluster 引用范围、对齐、重叠与 refcount 一致性：

- 文件过短、magic 不符、version 不是 3（v1/v2 及其他版本返回 `UNSUPPORTED`）、`cluster_bits` 不在 9..21、虚拟容量为 0 或非 512 倍数、`header_length` 小于 104 / 非 8 倍数 / 超过 cluster / 超过文件、header padding 非零等均为 `LAYOUT_ERROR`
- 明确拒绝且返回 `UNSUPPORTED` 的能力：
  - 内部快照（`nb_snapshots != 0`）
  - 加密（`crypt_method` 为 1/2，或 FDE / 外部数据扩展）
  - 任何非零 `incompatible_features`（dirty、corrupt、external data、compression type、extended L2 及未知位）
  - 任何非零 `compatible_features`（含 lazy refcounts 和未知位）
  - 任何非零 `autoclear_features`（含 bitmaps、raw external data 和未知位）
  - `refcount_order != 4`
  - `compression_type` 非 0
  - L2 compressed cluster（bit 62）
  - bitmaps 扩展、external data 文件名扩展、crypto header 扩展
  - backing 缺失或未知的 `backing_fmt`、无 backing 却带 `BackingFormat` 扩展、未知路径/链策略（见 2.6/2.7）
- Header extension 解析：
  - 从 `header_length` 扫描到 `min(backing_file_offset, cluster_size)`（无 backing 时到第一个 cluster 末尾），校验长度、8 字节对齐 padding 为 0、END（type=0、length=0）存在、同类型扩展不重复
  - 接受 QEMU 默认 v3 镜像的 feature name table 扩展（长度必须为非零 48 字节条目的整数倍）、合法 `BackingFormat` 扩展（type `0xe2792aca`，长度非零、无 NUL、同类型不重复，取值为 `"raw"` 或 `"qcow2"`）和合法未知扩展；未知扩展仅跳过，不据此改变能力判断
  - 未知扩展不会被写回或修改；resize 只更新 header 的 size/L1/refcount 表字段，保留原扩展区
- Backing header 字段解析：
  - `backing_file_offset == 0` 时 `backing_file_size` 必须为 0；非 0 时 `backing_file_offset` 必须位于第一个 cluster 内且不早于 `header_length`，`backing_file_size` 必须在 1..1023 之间，`offset + size` 不得越过第一个 cluster 或文件末尾
  - backing 文件名从第一个 cluster 的 `backing_file_offset` 读取原始字节（最多 1023 字节），不要求 NUL 结尾，保留原始字节供路径策略校验；名称不得覆盖 header 或已扫描的 header extensions（扩展区 END 必须结束于 backing 偏移之前/边界内）
  - 缺 `BackingFormat` 扩展、未知格式名、格式扩展无 backing 时返回 `UNSUPPORTED`，不按文件内容探测格式；扩展长度 0、含 NUL、重复或边界越界返回 `LAYOUT_ERROR`
- 宿主文件大小不要求是 cluster 的整数倍：允许最后一个 L1 cluster 只包含所需 L1 表项的 QEMU 式截短尾部，也允许文件末尾存在额外未引用字节；但所有已引用区域必须落在文件范围内
- L1 表项：保留位必须为 0，offset 必须 cluster 对齐、非 0、低于 2^56 且完整位于文件内；不允许与 header / refcount table / refcount blocks / L1 表自身重叠
- L2 标准 descriptor（v3）支持四种合法状态，其余状态拒绝：
  - `bit0=0, offset=0, COPIED=0`：未分配（unallocated），无 backing 时读零，不占 refcount
  - `bit0=1, offset=0, COPIED=0`：zero-plain，恒读零，不占 host cluster、不计 refcount；`COPIED=1` 判为 `LAYOUT_ERROR`
  - `bit0=1, offset!=0`：zero-allocated，恒读零但仍占用 offset 指向的 host cluster；offset 必须满足与普通项相同的 cluster 对齐、低于 2^56、位于文件内且不与任何元数据或 L2 表重叠，并计入期望 refcount；`COPIED` 可 0/1
  - `bit0=0, offset!=0`：普通数据 cluster；offset 规则同上并计入 refcount
  - L2 保留位（bit1–8、bit56–61）必须为 0；`offset=0` 且 `COPIED=1` 判为 `LAYOUT_ERROR`；compressed（bit62=1）返回 `UNSUPPORTED`，compressed 且 `COPIED=1` 判为 `LAYOUT_ERROR`
  - `COPIED` 只作为提示，不作为 COW 判断依据；COW 始终按 refcount 决定
- Refcount table：`refcount_table_clusters` 非 0 且字节数不超过 8 MiB；offset 必须 cluster 对齐、非 0、完整位于文件内；表项保留位为 0，非零项必须 cluster 对齐、低于 2^56、完整位于文件内且不与其它元数据重叠
- 所有固定元数据 cluster（header、refcount table、refcount blocks、L1 表，以及去重后的 L2 表）和所有被引用的 host cluster（普通数据、zero-allocated 占用的 cluster）都会被汇总为期望引用计数，与 refcount block 中的 16-bit 实际值逐一比较：
  - 引用计数不足、过多、未引用却非 0（leak）、共享 L2 表或共享数据/zero-allocated cluster 的计数不一致均返回 `LAYOUT_ERROR`
  - 同一 L2 表可被多个 L1 项共享；同一 host cluster 可被多个普通/zero-allocated L2 项共享，但 refcount 必须等于实际引用次数
- 不带 `SAFE_REPAIR` 的打开不写镜像，也不自动修复任何损坏或 dirty/corrupt 镜像：干净镜像返回 `OK + CLEAN`，仅存在可修复的泄漏/过度引用时返回 `LAYOUT_ERROR + REPAIRABLE`，under-count、结构损坏和 dirty/corrupt 等返回 `LAYOUT_ERROR + UNREPAIRABLE`，均保持原文件不变；可写 `SAFE_REPAIR` 仅按 2.9 修复泄漏/过度引用，其余损坏仍返回 `LAYOUT_ERROR + UNREPAIRABLE` 且不修改文件

### 2.3 数据面

- `read_at`：未分配 cluster（或未分配 L2 项）有 backing 时回退读取 backing（父盘无数据、未分配或超出父盘容量部分读零），无 backing 时读零；zero cluster（zero-plain / zero-allocated）始终读零且**不回退** backing；普通 cluster 从宿主数据 cluster 读取；读取路径按 guest cluster 分段
- `write_at`：按 cluster 分段写入
  - 首次写入 guest 区域时按需分配 L2 表和/或数据 cluster，并维护 refcount
  - **整 cluster 写零**（`write_at` 整 cluster 全零数据或 `fill_range(..., 0)` 覆盖整 cluster）：目标变为 zero-plain descriptor，不分配数据 cluster；若原有普通或 zero-allocated 映射则释放旧 host cluster 引用计数；L2 表被共享时先对 L2 表做 COW，再发布 zero-plain。带 backing 的子盘上，对未分配 cluster 的整 cluster 写零也会创建 L2 表并写入 zero-plain，以阻止读取回退父盘
  - 对无 backing 镜像的未分配区域写整零或部分零不分配 L2 表或数据 cluster，宿主文件不变；带 backing 的子盘部分写未分配 cluster 时，先从 backing 拷贝整 cluster 背景（父盘无数据/越界补零），再覆盖写入数据并分配普通数据 cluster；整 cluster 非零写直接分配并写入数据，无需读取父盘
  - **部分写**保留 cluster 内未写入的旧数据；部分零写落在未分配/zero cluster 上不分配真实数据（带 backing 的未分配 cluster 部分零写按上一项物化父盘背景）；部分非零写落在 zero-plain/zero-allocated cluster 上按零背景分配真实数据 cluster（**不读取 backing**），并释放旧 zero-allocated cluster 引用计数；部分写落在共享普通数据 cluster（refcount > 1）上执行数据 COW
  - 修改共享 L2 表（refcount > 1）时分配新 L2 表并拷贝表项，普通项和 zero-allocated 项都增加引用的 host cluster 引用计数，拷贝后的 `COPIED` 清零；zero-plain 保持 zero-plain；旧 L2 表引用计数递减
  - 发布顺序为先写数据/新表内容并建立 refcount，最后更新 L1/L2 表项；失败路径回滚本次未发布的新 cluster 引用和 L2 COW 增量
  - 分配器按块扫描空闲 cluster，按需创建新的 refcount block；refcount table 容量耗尽时分配新的连续 refcount table 区域、写回 header 偏移后释放旧表 cluster；refcount 增量检查 16-bit 上限；释放到 0 的 cluster 通过回退扫描游标优先被后续分配复用
- `fill_range`：按字节值填充任意范围，跨 cluster 分段；值为 0 时复用整/部分写零语义，其他值复用普通写语义
- `flush`：对宿主文件执行持久化屏障；只读打开时直接成功
- `close`：关闭宿主文件并释放内存
- `READ_ONLY`：允许读取、`flush`；拒绝 `write_at`、`fill_range`、范围 discard 和 `resize`（返回 `UNSUPPORTED`）
- 范围校验：越界、`offset + length` 溢出或空数据指针返回 `INVALID_ARGUMENT`；零长度且 `offset <= size_bytes` 返回成功

### 2.4 内部范围 discard

`api.h` 提供插件内部函数 `discard_range(img_instance* instance, uint64_t offset, uint64_t length)`，不进入公开 `img_instance` ABI 或 SDK：

- 带宽范围必须落在逻辑容量内，越界/溢出/空 `io` 或空 context 返回 `INVALID_ARGUMENT`；零长度且 `offset <= size_bytes` 返回成功
- 只读镜像或处于不支持状态的镜像返回 `UNSUPPORTED`
- `offset` 必须 cluster 对齐；`length` 必须 cluster 对齐，唯一例外是范围结束位置恰好等于逻辑容量且逻辑容量不是 cluster 整数倍（QEMU 式尾部不完整 cluster 特例），此时覆盖最后一个不完整 tail cluster；其他非对齐范围返回 `UNSUPPORTED`
- 对每个被覆盖的整 cluster：
  - 未分配或 zero-plain 保持原状（无需元数据修改）；**带 backing 的子盘**上未分配 cluster 的 discard 会创建 L2 表并写入 zero-plain，阻止回退父盘
  - 普通或 zero-allocated cluster 变为 zero-plain，并递减/释放原 host cluster 的 refcount；共享 L2 表先做 L2 COW；共享数据 cluster 只递减本引用计数，不影响其它引用
  - 尾 cluster 特例按整 cluster 变为 zero-plain 处理（逻辑容量之外的字节本就不可寻址）
- discard 不是安全擦除：不保证宿主文件物理清零或打洞，也不改变宿主文件长度；插件不做 `compact`（QCOW2 格式没有原生 compact 能力，紧凑化属于 `qemu-img convert`、`virt-sparsify`、`qemu-nbd --discard=unmap` 等外部工具/宿主层流程）
- 不自动释放变空的 L2 表（数据与 zero-allocated host cluster 会被释放并可复用），也不在 discard 中自动修复损坏镜像

### 2.5 `img_instance_resize`（standalone v3 基础盘）

- 新容量必须大于 0、为 512 字节整数倍、不超过 `INT64_MAX` 且满足当前 cluster 几何的 L1 上限；否则返回 `INVALID_ARGUMENT` 且不修改镜像
- 只读镜像或处于不支持状态的镜像返回 `UNSUPPORTED`；新容量等于当前容量成功且不改动镜像
- **带 backing 的镜像阶段 3 不支持 resize**：无论新容量为何（包括同尺寸）都返回 `UNSUPPORTED`，不修改子盘 header/宿主文件，也不触碰父盘；容量与 `io.size_bytes` 保持不变
- 扩容（grow）：
  - 更新 header `virtual_size` 和 `l1_size`
  - 若新 L1 项仍落在现有 L1 表 cluster 内，则原地清零新增 L1 项；否则通过连续 cluster 分配器分配新的 L1 表 cluster、拷贝旧 L1 项、清零新增项，一次性更新 header 的 `virtual_size`/`l1_size`/`l1_table_offset`/refcount 表字段，并释放旧 L1 表 cluster 引用计数
  - 必要的 refcount block/table 会按需扩展；新增 guest 区域读零，已有数据与已有 L2 映射保持不变
  - 连续分配受 host 偏移 2^56 上限、refcount table 8 MiB 上限和连续空闲 run 限制，不满足时返回 `UNSUPPORTED` 并释放本次未发布的分配
- 缩容（shrink）：
  - 更新 header `virtual_size` 和 `l1_size`；释放新容量之外所有 guest cluster 的 L2 映射与普通/zero-allocated host cluster 引用计数（共享 L2 表被整体丢弃时只递减 L2 表计数，不重复释放数据）
  - 新容量落在 cluster 中间时：保留边界 cluster 前缀数据，边界普通数据 cluster 若被共享则 COW 后清零尾部，未共享则原地清零尾部，保证再次扩容时不暴露旧数据；边界 zero/未分配 cluster 无需改动
  - 涉及部分保留的共享 L2 表时先做 L2 COW；超出新 `l1_size` 的 L1 项清零并释放其 L2 映射；丢弃的 L1 表尾 cluster 递减引用计数
  - 缩容完成后在安全条件下把宿主文件尾部未引用 cluster 截短到最后一个非零 refcount cluster 的末尾（不扩展文件）
  - 已有保留区域的数据保持不变；再次扩容时旧尾部数据读零
- 失败处理：参数/容量校验在修改前完成；扩容写入或 header 更新失败时释放本次新分配 cluster 并尽力恢复原 header 字段；其他内部 I/O 失败返回对应错误，不自动修复
- 与 QEMU 5.2 互操作：支持打开并 resize QEMU 生成形态的 v3 standalone 镜像（含 feature name table 扩展、合法未知扩展、非 cluster 整数倍文件尾部、zero-plain/zero-allocated descriptor）；backing 镜像可打开/读写/COW，但 resize 返回 `UNSUPPORTED`；含快照/bitmap 等不支持特性的镜像在打开阶段已拒绝

### 2.6 Backing 解析与镜像链（阶段 3）

- 打开镜像时先解析 header 的 `backing_file_offset`/`backing_file_size` 与 `BackingFormat` 扩展（见 2.2）；无 backing 时行为与阶段 2 standalone 完全一致
- 只有声明了 `BackingFormat` 的合法 backing 才会被跟随，支持：
  - `backing_fmt=qcow2`：父盘必须是同一阶段 3 profile 的 v3 QCOW2（可继续带 backing，形成多级链）；递归执行同样的 header/扩展/feature/L1/L2/refcount 严格校验
  - `backing_fmt=raw`：父盘按普通 raw 文件只读数据使用（逻辑容量为打开时宿主文件大小），不检查内容格式
- 显式格式绑定：缺失 `BackingFormat`、未知格式、`backing_fmt=qcow2` 指向非 v3 QCOW2 文件等返回明确错误（`UNSUPPORTED` / `LAYOUT_ERROR`），绝不按内容探测格式，也不把声明为 raw 的文件按 QCOW2 解析
- 父盘始终通过只读路径打开（POSIX `O_RDONLY`/Windows `GENERIC_READ`），父盘的 header、refcount、数据与内容在任何子盘操作中都不会被修改；子盘 refcount 只统计子盘自身 host cluster（L2、数据等）
- 链限制：以打开的子盘为深度 1，整条链最多 16 个镜像（即最多 15 层父盘）；超过深度返回 `UNSUPPORTED`。沿链以打开文件的 `(volume, file id)` 身份去重，检测自环、多文件环路以及同一文件在链中重复出现，命中返回 `UNSUPPORTED`
- 读取回退：未分配 L2 cluster 或 L2 unallocated 项回退读取 backing；父盘无数据、unallocated、raw 无数据或请求超出父盘逻辑容量时补零；多层链逐级回退。zero-plain / zero-allocated cluster 不回退 backing，恒读零
- 子盘写入与 COW：
  - 部分写未分配 cluster 时先从 backing 拷贝整 cluster 背景（父盘无数据/越界部分补零），再写入新数据并分配子盘普通数据 cluster；整 cluster 非零写直接分配写入
  - 整 cluster 写零（含 `fill_range(..., 0)`）或 discard 在子盘上写入 zero-plain（必要时创建 L2 表），阻止回退父盘；对已有普通/zero-allocated 映射释放其 refcount
  - 部分写 zero cluster 不读取 parent，按零背景分配；共享 L2 表/共享数据 cluster 的 COW 语义与 standalone 相同（先 L2 COW，再按 refcount 做数据 COW）
  - 父盘数据变化对子盘未分配区域的读取立即生效；每次打开子盘都会重新校验父盘链元数据
- `resize` 对带 backing 的镜像（无论 grow/shrink/同尺寸）返回 `UNSUPPORTED` 且不修改子盘、父盘与逻辑容量
- 内部 `discard_range` 在子盘上按整 cluster 置为 zero-plain，保持子盘 refcount 自洽并阻止回退父盘

### 2.7 Backing 路径策略

路径策略独立于 QCOW2 格式实现（`mkfs/formats/common/path_policy.c/.h`），以引用所在镜像的目录为根目录：

- 只允许受限相对路径：UTF-8/ASCII 可打印、长度 1..1023、无 NUL/控制字符；`/` 与 `\` 都作为分隔符；拒绝空分量、尾随分隔符、`.`/`..`（`.` 规范化去除，`..` 一律拒绝）、Windows 保留设备名（CON/PRN/AUX/NUL/COM1–9/LPT1–9）及 `<>:"|?*` 等字符
- 拒绝 POSIX 绝对路径（`/...`）、Windows 盘符路径（`C:...`）、UNC/设备路径（`\\server\share`、`\\?\...`、`//...`）、protocol/URL 形式（`http:`、`file:`、`nbd:` 等）以及任何包含冒号的名称
- 解析后路径必须仍位于根目录树内：POSIX 使用目录句柄 + `openat`，逐分量 `O_NOFOLLOW` 拒绝任意符号链接（包括最终文件与中间目录）；Windows 逐分量检查 `FILE_ATTRIBUTE_REPARSE_POINT`，最终句柄使用 `FILE_FLAG_OPEN_REPARSE_POINT` 校验属性并对 `GetFinalPathNameByHandleW` 的规范化结果做根目录前缀（大小写不敏感）检查，防止符号链接/junction/重解析点逃逸
- 允许根目录树内的受限子目录（如 `sub/base.qcow2`）；最终目标必须是普通文件，目录、设备等返回 `UNSUPPORTED`
- 父盘文件缺失返回 `NOT_FOUND`；策略拒绝（绝对/`..`/协议/控制字符/符号链接逃逸/深度/环等）返回 `UNSUPPORTED`；不向调用方暴露宿主绝对路径

### 2.8 内部 overlay 创建 API

`api.h` 的 `open_options` 增加内部创建选项（不进入公开 SDK；公开插件入口仍传 `NULL` 创建 standalone 基础盘）：

- `backing_file`：写入 overlay header 的相对 backing 文件名，经上述严格路径策略规范化/校验；为 `NULL` 时若给了 `backing_path` 则取其 basename
- `backing_format`：必须是 `"raw"` 或 `"qcow2"`；缺失/空串属于调用参数错误（`INVALID_ARGUMENT`），未知格式返回 `UNSUPPORTED`
- `backing_path`：可选的受信任宿主路径（内部调用方提供），必须与按相对策略解析到的文件身份一致；不一致返回 `UNSUPPORTED`
- 创建前以只读方式打开并校验父盘（qcow2 父盘递归校验整条链；raw 父盘校验为普通文件），检查父盘身份不与新文件冲突；任何失败都清理本次新建文件（预存在空文件恢复为 0 字节），不修改父盘
- 生成布局：header 112 字节 + `BackingFormat` 扩展（type `0xe2792aca`，值 `"raw"`/`"qcow2"`）+ 显式 END，backing 文件名紧随 END 存放于第一个 cluster 内（QEMU 风格 `backing_file_offset/size`，不写 NUL 结尾）；header 的 feature mask、refcount_order、header_length、compression_type 与 standalone 相同；L1/refcount table/block 初始布局与 standalone 空白盘一致，不分配 L2/数据 cluster
- 名称加扩展区必须落在第一个 cluster 内（512 B cluster 时可用名称空间约 376 字节），否则 `INVALID_ARGUMENT`；名称超过 1023 字节或违反路径策略返回 `UNSUPPORTED`
- 创建的 overlay 可被 QEMU 5.2/10.1 识别（`qemu-img info --backing-chain`、`qemu-img check` 通过）并可重新由本插件打开、读取回退与 COW 写入；也能打开 QEMU 生成形态（含 feature name table、`backing_fmt` 扩展、END 后紧跟 backing 名、无 NUL 结尾）

### 2.9 `SAFE_REPAIR` 泄漏修复（等价 `qemu-img check -r leaks`）

可写 `open` 带 `IMG_OPEN_FLAG_SAFE_REPAIR` 时，在完整元数据校验通过后，可以对 refcount 高于实际引用次数的 cluster 做受限修复：

- 仅修复“实际 refcount 大于期望引用次数”的 cluster：未引用却 refcount 非零的泄漏 cluster（期望 0）和 refcount 大于实际引用次数的过度计数（期望 > 0），把 refcount 条目下调为期望值；语义与 `qemu-img check -r leaks` 对 `Leaked cluster ... refcount=N reference=M` 的处理一致
- 修复严格受以下边界约束：
  - 先完成全部结构校验（header/扩展/feature、L1/L2、refcount table/block、偏移对齐、重叠、保留位、压缩/不支持能力、引用归属等），结构校验失败直接返回 `LAYOUT_ERROR + UNREPAIRABLE`，不写任何字节，不会出现部分修复
  - 只下调已有 refcount block 内的 16-bit 条目，不分配/移动/删除任何 cluster，不改变 L1/L2 表、数据、header 或文件大小
  - 不修复 under-count（实际 refcount 小于期望引用次数）、缺失 refcount block/table、保留位/重叠/截断等结构损坏；这些返回 `LAYOUT_ERROR + UNREPAIRABLE`，等价能力需要 `qemu-img check -r all` 式 refcount 重建，本插件不做
  - 只修复当前打开的顶层镜像；backing 父盘链始终以严格模式只读打开，父盘的泄漏/损坏不修复，父盘校验失败时顶层打开返回 `LAYOUT_ERROR + UNREPAIRABLE` 且不修改父子文件
  - 写回所有变更的 refcount block 后执行 `io_sync` 持久化屏障；I/O 失败返回 `IO_ERROR + UNKNOWN`
- 公开打开状态与标志组合：
  - 干净镜像：普通打开、`READ_ONLY`、可写 `SAFE_REPAIR`、`READ_ONLY | SAFE_REPAIR` 都返回 `OK + CLEAN`；只读组合仍拒绝写、`fill_range`、`discard`、`resize`
  - 不带 `SAFE_REPAIR`（可写或只读）遇到可修复泄漏/过度引用：在完成检测后返回 `LAYOUT_ERROR + REPAIRABLE`，不写盘、不返回有效 `img_instance`
  - 可写 `SAFE_REPAIR` 遇到可修复泄漏/过度引用：完成修复并 `flush` 后返回 `OK + CLEAN`
  - `READ_ONLY | SAFE_REPAIR` 遇到可修复泄漏/过度引用：返回 `UNSUPPORTED + REPAIRABLE`，不写盘、不返回有效 `img_instance`
  - `MUST_CREATE | SAFE_REPAIR`：由公共 `validate_open_flags` 统一返回 `UNSUPPORTED + UNKNOWN`，不创建文件
  - 不支持特性/版本返回 `UNSUPPORTED + UNKNOWN`；文件不存在、I/O 或参数错误返回既有状态和 `UNKNOWN`
  - 内部校验函数在只检查模式检测到可修复泄漏时返回 `UNSUPPORTED`；公开 `open` 根据标志组合将可修复结果映射为上述 `LAYOUT_ERROR + REPAIRABLE` 或 `UNSUPPORTED + REPAIRABLE`，不把内部返回码直接暴露为普通打开结果
- 与 QEMU 对照：泄漏 cluster（如异常终止后遗留的已分配未引用 cluster）可由可写 `SAFE_REPAIR` 修复后重新通过 QEMU `qemu-img check`；under-count 场景 `qemu-img check -r leaks` 同样不能完成修复（需要 `-r all` 重建），本插件明确拒绝并保持文件不变

## 3. 公开行为与错误映射

| 情况 | 返回状态与 `image_state` |
| --- | --- |
| 参数非法、容量非 512 倍数、零容量、非法 cluster size、越界读写/discard、backing 名称放不进 header cluster、创建时缺失 `backing_format` | `INVALID_ARGUMENT + UNKNOWN` |
| 干净镜像的普通打开、`READ_ONLY`、可写 `SAFE_REPAIR`、`READ_ONLY \| SAFE_REPAIR` | `OK + CLEAN` |
| 不带 `SAFE_REPAIR`（可写或只读）检测到可修复泄漏/过度引用 | `LAYOUT_ERROR + REPAIRABLE`（不修改文件） |
| 可写 `SAFE_REPAIR` 检测到可修复泄漏/过度引用 | `OK + CLEAN`（修复并 flush） |
| `READ_ONLY \| SAFE_REPAIR` 遇到需要修复的泄漏/过度引用 | `UNSUPPORTED + REPAIRABLE`（不修改文件） |
| under-count、缺失 refcount 结构、重叠/保留位等结构损坏（含带可写 `SAFE_REPAIR`） | `LAYOUT_ERROR + UNREPAIRABLE`（不修改文件） |
| 父盘链泄漏或损坏且未被修复（含顶层可写 `SAFE_REPAIR`） | `LAYOUT_ERROR + UNREPAIRABLE`（父子文件不变） |
| `MUST_CREATE \| SAFE_REPAIR` | `UNSUPPORTED + UNKNOWN`（不创建文件） |
| `SAFE_REPAIR` 写回 refcount block 或同步失败 | `IO_ERROR + UNKNOWN` |
| 文件不存在（含 backing 父盘缺失或受信任 `backing_path` 缺失） | `NOT_FOUND + UNKNOWN` |
| `MUST_CREATE` 目标已存在 | `ALREADY_EXISTS + UNKNOWN` |
| 宿主文件读写/刷盘失败 | `IO_ERROR + UNKNOWN` |
| 内存分配失败 | `NO_MEMORY + UNKNOWN` |
| v1/v2/未知版本、不支持的特性、只读写入/fill/discard/resize、非 512 扇区、非对齐 discard、不支持的 resize 状态或几何上限、backing 缺失/未知/不支持的格式、路径策略拒绝、链深度超限/环路/重复文件、backing 镜像 resize | `UNSUPPORTED + UNKNOWN` |
| 损坏或不符合本 profile 的元数据布局（含 zero descriptor 非法组合/重叠、backing 字段/扩展越界、声明 `qcow2` 的父盘格式不符、父盘校验失败） | `LAYOUT_ERROR + UNREPAIRABLE`（除可修复泄漏/过度引用） |

## 4. 明确不支持（阶段 3 边界）

以下能力不会静默忽略或误写，遇到时明确拒绝：

- QCOW2 v2（compat=0.10）与旧 QCOW v1，且不提供降级输出；v2 QCOW2 也不能作为 qcow2 backing 父盘
- 绝对路径/盘符/UNC/设备路径、protocol/URL、`..` 逃逸、控制字符、符号链接/重解析点逃逸、根目录树外的 backing 路径；缺失或未知 `backing_fmt`（不按内容探测）；超过 16 层或带环/重复文件的 backing 链
- 带 backing 镜像的 `resize` / truncate
- backing 的 rebase、commit、stream、mirror/backup 等 QEMU block job 语义；插件内不提供把 overlay 合并进父盘或改写父盘的 API
- internal snapshot（含 VM state）；外部快照管理工具层的创建/切换流程（插件仅提供 overlay 创建/读写格式能力，不管理 VM 状态快照链）
- persistent dirty bitmaps 与 bitmaps 扩展
- 压缩 cluster（deflate/zlib、zstd）及 `compression_type=1`
- 加密（AES-CBC、LUKS）与相关扩展
- Lazy refcounts、dirty bit、corrupt bit、无 `SAFE_REPAIR` 打开时的任何写入或自动修复；`SAFE_REPAIR` 仅支持上述 over-reference/leak 下调，不做 under-count 补引用、refcount 结构重建或结构损坏修复
- Extended L2 entries（子 cluster）
- external data file / `data_file_raw`
- 非 16-bit refcount（`refcount_order != 4`）
- preallocation（metadata/falloc/full）、nocow
- QCOW2 原生 compact 能力（compact 是外部工具流程，不是 on-disk 格式能力）
- 宿主层 hole punching / discard passthrough 下传、安全擦除保证
- 未知 incompatible / compatible / autoclear feature 的忽略或自动清除

## 5. 代码结构

插件按 QCOW2 领域模型组织，内部文件和符号不带 `qcow2` 前缀（目录本身已区分）：

- `api.h`：插件内部选项（含 backing overlay 创建选项）、内部打开入口与 `discard_range`（不进入公开 SDK）
- `endian.c/.h`：大端读写与 checked arithmetic
- `io.c/.h`：宿主文件定位读写、同步、UTF-8 路径删除封装，复用 `formats/common/`
- `geometry.c/.h`：cluster 几何、L1 需求与空白布局固定点规划
- `header.c/.h`：v3 header 编解码、feature/字段校验、header extension 扫描与 backing header 字段/backing 名原始字节解析
- `backing.c/.h`：`BackingReference` 领域模型与 `BackingFormat` 名称解析（不解析路径）
- `mapping.c/.h`：L1/L2 表项与标准 cluster descriptor（unallocated/normal/zero-plain/zero-allocated/compressed 判定）编解码
- `refcount.c/.h`：refcount table 表项与 16-bit refcount block 条目编解码
- `validate.c/.h`：打开路径的 L1/L2/refcount/重叠/引用一致性校验（含 zero descriptor 规则）
- `disk.c/.h`：创建写入（含 backing overlay header 扩展/文件名与布局）、镜像链打开/深度与环路检测、读取回退、cluster 分配与回收、零写/discard、COW、resize 与 `img_instance` 嵌入 ByteIO 数据面
- `plugin.c`：公开插件描述与入口
- `formats/common/path_policy.c/.h`：独立于格式的受限相对路径规范化、根目录约束、只读打开、符号链接/重解析点防护与文件身份计算

## 6. 测试

`mkfs/tests/qcow2_tests.cpp` 通过内部 `open_with_options` 和 `discard_range` 覆盖：

- 插件描述与 `.qcow2` 扩展名
- 默认/多种 cluster size 创建布局、header/END、refcount 固定点与内部选项校验
- 排他创建、预存在文件保护、空文件初始化、并发 `MUST_CREATE`
- header/feature/扩展的 `UNSUPPORTED` 与 `LAYOUT_ERROR` 分类
- L1/L2/refcount table/block、重叠、共享引用与 leak 校验
- 未分配读零、分配写、部分写、跨 cluster 写、尾部写、fill、flush、重开
- zero-plain / zero-allocated 读取、整/部分零写、`fill_range` 零写、共享 L2/数据 COW、zero descriptor 负向校验
- discard 对齐/尾部特例/越界/只读、zero-alloc/共享数据与共享 L2 COW、refcount 释放与 cluster 复用
- resize grow/shrink（含非 cluster 对齐、L1 原地扩容与搬迁、共享数据边界 COW、共享 L2 丢弃、宿主文件尾部截短、再次扩容不复活旧数据）、非法参数/只读/溢出与失败不改动镜像
- 外部/QEMU 兼容形态样本（feature name table、zero descriptor、附加文件尾、截短 L1 尾部）与负向畸形元数据
- 大小规模测试：多 refcount block 分配与 refcount table 增长
- 阶段 3 backing：
  - backing header 字段/`BackingFormat` 扩展解析与畸形样本（越界/重叠/缺失 END/长度 0/含 NUL/重复/未知格式/缺格式/无 backing 的格式扩展/非 NUL 结尾/feature 拒绝）
  - 路径策略负向（POSIX 绝对、盘符、UNC/设备、protocol、`..`、控制字符/NUL、非法 UTF-8、保留设备名、尾点/尾空格、通配符、空分量、目录逃逸、符号链接/目录 junction 逃逸、缺失父盘、目录父盘）与根树内子目录/`.` 规范化正向
  - 多级 QCOW2 链读取回退、COW 写入、父盘/中间盘内容哈希不变、父盘数据变化读取语义、零/`discard` 隔离、raw backing、超出父盘容量读零、零分配 descriptor 不回退
  - 环（自环/双文件环）、16 层深度上限与第 17 层拒绝且不留文件
  - 内部 overlay 创建（raw/qcow2/受信任路径/派生 basename/QEMU 风格 feature table）、创建失败回滚与清理、`MUST_CREATE`/`ALLOW_CREATE`、名称超长、格式校验、父盘损坏/缺特性拒绝、backing resize 不变性、QEMU 风格 overlay COW 写入
  - `SAFE_REPAIR` 泄漏修复与状态矩阵：过度计数（data cluster refcount 2→1）与泄漏 cluster（free cluster refcount 1→0）可写修复并保持数据、返回 `OK + CLEAN`、修复后严格重开；不带 `SAFE_REPAIR` 检测到泄漏/过度引用返回 `LAYOUT_ERROR + REPAIRABLE` 且文件字节不变；`READ_ONLY | SAFE_REPAIR` 对干净镜像返回 `OK + CLEAN`、对可修复泄漏返回 `UNSUPPORTED + REPAIRABLE` 且文件字节不变；under-count 和泄漏叠加结构损坏返回 `LAYOUT_ERROR + UNREPAIRABLE` 且文件字节不变、无部分写回；`MUST_CREATE | SAFE_REPAIR` 返回 `UNSUPPORTED + UNKNOWN` 且不创建文件；缺失文件返回 `NOT_FOUND + UNKNOWN`；父盘泄漏不修复、父盘字节不变、顶层打开返回 `LAYOUT_ERROR + UNREPAIRABLE`；只读 `SAFE_REPAIR` 干净镜像仍拒绝写

`mkfs/tests/loader_tests.cpp` 与 `cli_tests.cpp`、`windows/img-host` 测试覆盖 `.qcow2` 扩展名匹配、`--format qcow2`、干净镜像 `--yes` 重开（普通打开不带 `SAFE_REPAIR`）和插件发现。
