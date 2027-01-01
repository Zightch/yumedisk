# BlockView SDK 分层与统一接口

进度归档引用：`docs/progress/README.md`。完成项按 `docs/development/workflow.md` 即时归档到 `docs/progress/YYYY-MM-DD.md`，不回填本文件。

## 目标要求

- 将现有 img SDK 更名为 BlockView SDK，公开核心对象为 `BlockView`（C 类型 `block_view`），统一表示逻辑上连续、可按字节随机存取的存储空间。
- 区分 BlockView 与 Media：
  - BlockView：`[0, size_bytes)` 连续字节空间，提供范围校验后的 `read_at`、`write_at`、`fill_range`、`flush`；可选只读、`resize`、`discard` 能力。整盘 BlockView 与分区 BlockView 使用同一接口。
  - Media：只保留 BackendRust / Windows 存储栈语义，向存储栈提供槽回调或页句柄；其他 Media 类型保持现状。`OtherFmtFileMedia` 是唯一把已打开整盘 BlockView 适配为 Media 的组件。
- 三条路径保持独立：
  1. Windows 存储栈路径：Windows 处理分区表、卷、文件系统；镜像来源通过 block 插件打开整盘 BlockView，再由 `OtherFmtFileMedia` 提供给 Media。该路径不使用用户态 partition / filesystem 库。
  2. mkfs 路径：`yumedisk-mkfs` 通过 block 插件打开/创建整盘 BlockView → `partition-format` 创建/写入 GPT/MBR 并产出分区 BlockView → `filesystem-format` 在每个分区 BlockView 上格式化文件系统。
  3. 文件管理器路径：`file-manager` 通过 block 插件打开已有整盘 BlockView → `partition-parse` 解析 GPT/MBR 并产出分区 BlockView → 对每个分区 BlockView 调用 `filesystem-mount` 构造文件系统实例 → 进入交互式命令行等待输入并执行文件操作。只处理已经格式化的盘。
- 拆分格式化与使用版本：
  - `partition-format` 只给 mkfs 使用，负责创建/写入分区表；`partition-parse` 只给 file-manager 使用，负责解析已有分区表，不修改表。
  - `filesystem-format` 只给 mkfs 使用，负责写入文件系统；`filesystem-mount` 只给 file-manager 使用，负责挂载并暴露基础文件操作，不格式化。
- `file-manager` 组合基础文件操作实现复制、单分区移动/剪切和跨分区剪切；基础文件操作由 `filesystem-mount` 提供。
- 同步更新所有调用方、产物命名、SDK 打包、文档和进度记录；不保留旧 `img` 公共名称或 ABI 2 兼容层。

## 当前现状

- `mkfs/include/img/` 以 `img_status`、`img_io`、`img_plugin_desc` 定义 ABI 2；`img_io` 已提供 `read_at` / `write_at` / `fill_range` / `resize` / `flush` / `close`，插件打开结果包含 `image_state`，支持 `SAFE_REPAIR`。
- `mkfs/src/partition/` 包含 GPT/MBR 布局、写入和基于 `img_io` 的分区视图，只服务 mkfs 创建流程，没有独立的解析版本。
- `mkfs/src/fs/` 只实现 FAT16/FAT32/exFAT/NTFS 格式化，没有运行时挂载和文件操作接口。
- 尚无 `partition-format` / `partition-parse`、`filesystem-format` / `filesystem-mount` 的拆分，也没有用户态 `file-manager`。
- `windows/host-media` 中 `OtherFmtFileMedia` 已把 `img_io` 包装成 Media，其他 Media 保持现有实现；`windows/img-host`、`server/internal/imgplugin` 和 rust-cli / tauri-client 仍使用 img 名称与 ABI 2。
- 公开文档为 `docs/public/img-sdk.md`，SDK 打包文档为 `docs/public/sdks.md`；尚无 BlockView SDK 文档或命名。

## 工作内容

按以下顺序执行：

1. **完成 BlockView SDK 公共契约与命名切换**
   - 将公开头整理为 `block/block_status.h`、`block/block_view.h`、`block/block_plugin.h`；核心类型改为 `block_status`、`block_view`、`block_plugin_desc`。
   - 常量与宏统一为 `BLOCK_STATUS_*`、`BLOCK_OPEN_FLAG_*`、`BLOCK_PLUGIN_ABI_VERSION`（升为 `3`）；入口符号改为 `yumedisk_block_plugin_entry`；插件产物改为 `yumedisk-block.<format>.dll/.so`。
   - 公开 `block_view` 核心操作：`size_bytes`、`read_at`、`write_at`、`fill_range`、`flush`、范围校验访问函数；提供 `block_view_slice(parent, offset, size)` 构造有限范围子视图，并规定子视图与父视图的所有权和释放规则。
   - `image_state`、`SAFE_REPAIR`、`MUST_CREATE` 等仍属于插件打开/创建语义和 provider 结果，不进入普通分区或文件系统使用的 BlockView 通用接口。
   - 同步迁移插件加载器、第一方插件导出、测试和构建脚本；删除旧 `img` 头文件、旧符号与 ABI 2 分支。
2. **拆分并实现分区表库**
   - 把 GPT/MBR 布局计算、表项编码、CRC、字节序、分区描述和范围校验提取为共享内部组件。
   - 实现 `partition-format`：供 mkfs 调用，在整盘 BlockView 上规划并写入 GPT/MBR，返回各分区 BlockView；不提供运行时解析入口。
   - 实现 `partition-parse`：供 file-manager 调用，读取并校验已有 GPT/MBR，返回各分区 BlockView；不写入分区表；分区表缺失、损坏或不支持时返回错误且不产出分区 BlockView。
   - mkfs 改用 `partition-format`，删除 `mkfs` 内重复的分区布局、写表和分区视图实现。
3. **拆分并实现文件系统库**
   - 提取 `filesystem-format`：把 mkfs 现有 FAT16/FAT32/exFAT/NTFS 格式化实现迁入，输入一个分区 BlockView 和格式化参数，只负责写入新文件系统。
   - 实现 `filesystem-mount`：输入一个分区 BlockView，识别并挂载支持的文件系统，暴露基础文件操作：打开、读取、写入、定位、截断、flush、关闭、删除、列目录、stat、mkdir、单分区内 move/rename。不提供格式化入口；不支持的文件系统返回错误且不暴露文件操作。
   - 两个入口共享磁盘结构、几何计算和校验等内部代码，但公开 API 分离。
   - 运行时文件系统先打通至少一种现有格式的最小读写路径，再按实际需要接入其他格式，不为未使用格式预建抽象。
   - mkfs 改用 `filesystem-format`，删除 `mkfs/src/fs/` 中仅供格式化使用的旧入口重复代码。
4. **调整 mkfs 编排**
   - `yumedisk-mkfs` 按“block 插件打开/创建整盘 BlockView → `partition-format` 写分区表并产出分区 BlockView → `filesystem-format` 格式化各分区 BlockView”执行。
   - 保留现有命令行参数、修复确认行为、安全修复规则和错误输出；仅同步 BlockView SDK 命名、插件 ABI 3 和共享库调用。
5. **实现用户态 file-manager**
   - 新增 `file-manager` 可执行程序：通过 block 插件宿主打开已有镜像得到整盘 BlockView；调用 `partition-parse` 得到分区 BlockView；对每个分区调用 `filesystem-mount` 构造文件系统实例；进入交互式命令行等待输入并执行文件操作。
   - file-manager 自行组合复制、单分区移动/剪切和跨分区剪切：单分区移动优先调用文件系统的基础 move/rename，否则由基础读写和删除组合；跨分区剪切先复制并确认目标落盘，再删除源文件；失败时保留源文件并清理临时结果。
   - 只处理已有且受支持的已格式化盘；没有分区表或分区表不支持时不进入分区文件操作；分区文件系统不支持时不构造该分区文件系统实例。
   - file-manager 不依赖 Media、Windows 存储栈、SCSI 或 KMDF。
6. **保持 Windows 存储栈路径并同步现有调用方**
   - `OtherFmtFileMedia` 改为适配新 BlockView 接口，只负责把已打开的整盘 BlockView 暴露为 Media；其他 Media 实现保持不变。
   - 同步 `windows/img-host`（按 BlockView 命名整理为 block 插件宿主）、rust-cli、tauri-client 的文件盘挂载/修复路径和 server 插件加载器的类型、符号、插件文件名与 ABI 3 检查；除命名和 ABI 适配外不改变各调用方现有业务行为。
   - 确认用户态 partition / filesystem 库不进入 Media 路径，Windows 路径不依赖这些库。
7. **同步文档、打包与进度**
   - 将 `docs/public/img-sdk.md` 改为 `docs/public/blockview-sdk.md`，更新 `docs/public/sdks.md` 的包名、manifest 字段（`block_plugin_abi_version`）、文件清单和说明。
   - 更新 `docs/projects/mkfs/`、`docs/projects/rust-cli/`、`docs/projects/tauri-client/`、server 相关文档及其他引用 `img` SDK/ABI 2 的内容；删除旧名称说法，不保留双轨描述。
   - 每完成一个可独立验证的子步骤，按 `docs/development/workflow.md` 写入 `docs/progress/YYYY-MM-DD.md` 并提交；最终确认 `docs/tmp/` 不再保留已完成待办。

## 实现细节

- `block_view` 访问范围为 `[0, size_bytes)`；越界返回 `BLOCK_STATUS_INVALID_ARGUMENT`；长度为 0 且偏移不超过末尾时成功；`write_at` 不自动扩容；`fill_range` 按指定字节值填充。
- `flush` 是持久化屏障，必须把此前写入的可写底层数据提交到持久介质；子视图 `flush` 委托到根介质；`close` 不代替 `flush`。
- 子视图持有父视图引用：关闭分区子视图不关闭父整盘视图；根视图持有插件模块和底层资源，最后一个根视图关闭后释放。`block_view_slice` 在入口校验偏移、长度和父子关系。
- 只读和可选能力由视图或能力检查表达：只读视图拒绝写入、填充和 `resize`；分区视图 `resize` 返回 `BLOCK_STATUS_UNSUPPORTED`；不支持的能力在入口返回对应错误状态。
- 插件 ABI 3 保持 `open_result` 的 `struct_size` 与 `image_state` 校验规则；入口先写 `UNKNOWN`，按打开结果填写 `CLEAN` / `REPAIRABLE` / `UNREPAIRABLE`；旧的 ABI 2、`img_open_*`、`IMG_*` 宏和旧插件文件名不再兼容。
- BlockView SDK 与 Media 的边界固定：`OtherFmtFileMedia` 是唯一适配点；Media 不感知分区表和文件系统；分区/文件系统库不依赖 Media 或驱动协议类型。
- `partition-format`、`partition-parse`、`filesystem-format`、`filesystem-mount` 都只依赖 BlockView 核心接口，彼此不依赖；共享内部代码放在各自组件内部或公共下层组件，不复制规则。
- 文件系统运行时对文件操作的返回区分不支持、对象不存在、已存在、范围错误、I/O 错误和参数错误；删除和移动只修改目标文件系统结构，不越过分区范围。
- file-manager 交互命令只调用文件系统运行时提供的基础操作和组合层；跨分区复制/剪切使用分块读写，支持取消时清理目标临时文件，不修改源文件直到复制成功。
- 目录与组件按最小组件目录组织：公共头、block 插件宿主、分区库、文件系统库、file-manager 各自成组件目录；C 组件使用目录加源文件/头文件，不在同层平铺多个同前缀文件模拟分组。

## 测试工作

- BlockView 核心与 ABI 3：范围边界、零长度、填充、flush、只读拒绝、分区视图不支持 `resize`、子视图偏移与长度校验、父子引用释放顺序、插件入口与结构大小校验、旧 ABI 拒绝、`yumedisk-block.<format>` 发现和加载。
- 插件与格式回归：raw/VDI/VMDK/QCOW2 正常读写/创建/只读/`SAFE_REPAIR`/`image_state` 行为在新名称与新 ABI 下保持不变；`MUST_CREATE | SAFE_REPAIR` 等约束继续覆盖。
- 分区库：GPT/MBR 创建与写入、布局和 CRC、分区 BlockView 范围不越界；解析有效盘、备份表、损坏表、未知分区类型、空盘和无分区表场景；确认 `partition-parse` 不写盘、`partition-format` 不承担运行时解析。
- 文件系统库：格式化输出可被对应挂载入口重新识别；运行时挂载、打开/读取/写入/flush/关闭、删除、目录与单分区内 move；不支持格式、损坏超级块、越界和失败写入路径；必要时用系统工具或现有验证环境交叉核验。
- mkfs 回归：现有命令行参数、`--repair`/`--yes` 行为、生成镜像布局和错误输出在改用共享分区/文件系统库后保持；`mkfs` 构建与 CTest 在 MinGW、MSVC、Linux 均通过。
- file-manager 集成：用 mkfs 生成带分区和文件系统的整盘，脚本输入驱动交互命令，覆盖打开整盘、枚举分区、挂载文件系统、读/写/删除/移动、同分区剪切、跨分区复制和剪切、目标已存在、失败保留源文件、无分区表和不支持文件系统场景；确认只改变测试镜像中预期区域。
- Windows 存储栈路径与现有消费方回归：`OtherFmtFileMedia` 通过新 BlockView 适配整盘读写；rust-cli 的 `file ... repair=true`、tauri-client 的修复确认/取消/不可修复路径和挂载状态保持原有结果；其他 Media 类型测试不变；server 插件加载在 ABI 3 下通过且不启用自动修复。
- SDK 打包与文档：各平台包名、manifest 字段、插件 ABI 版本、文件清单和 SHA256 校验正确；公开头可独立编译示例插件；文档中不再有旧 `img` SDK 公共接口说法。需要时在 VM11 做 Windows release 手工挂载冒烟。

## 开发原则

- 极简核心原则：只实现 BlockView SDK 当前三条路径需要的能力；先打通“整盘 BlockView → 分区 → 文件系统 → 文件操作”的最小可运行路径，再扩展格式和命令；不预建未使用的分区、文件系统或文件操作抽象；容错只处理已确认的边界失败。
- 激进更新原则：直接把公开头、类型、符号、插件文件名和文档切换到 BlockView / block 命名，ABI 从 2 升到 3；删除旧 `img` 公共名称和 ABI 2 兼容分支，不在旧接口外再包一层过渡接口。
- 单一来源原则：BlockView 范围校验与切片、分区表磁盘结构/CRC/布局、文件系统磁盘结构和几何计算各自只有一个实现；`partition-format` 与 `partition-parse`、`filesystem-format` 与 `filesystem-mount` 只拆分能力入口，不复制解析或格式规则；Media 与 BlockView 不合并。
- 边界检查原则：BlockView 范围、只读和能力检查集中在视图入口；GPT/MBR 结构、CRC、重叠和范围校验集中在分区解析入口；文件系统超级块和结构校验集中在挂载入口；非法数据不进入上层文件操作。
- 结构重构与层次依赖原则：依赖方向固定为 file-manager / mkfs → 需要的 partition 或 filesystem 库 → BlockView 核心；partition 与 filesystem 库互不依赖，且不依赖 Media；插件加载与格式实现保持 provider 边界；目录按最小组件拆分，不保留旧入口和兼容层。
- 删除优先原则：实现新入口后删除旧 `img` 头、旧类型/宏、旧插件产物与加载分支、mkfs 内重复的分区与格式化代码，以及被共享库替代的旧路径；不保留已失去必要性的包装。
- 测试覆盖原则：覆盖 BlockView 越界与所有权、ABI 3 拒绝旧插件、分区解析失败与不写盘、文件系统读写成败路径、file-manager 跨分区组合操作和失败保留源文件、Windows Media 桥与现有修复路径回归；重构后删除失效旧测试。
- 文档跟随实现原则：随实现同步 `docs/public/blockview-sdk.md`、`docs/public/sdks.md`、mkfs/rust-cli/tauri-client/server 文档和项目分层说明；只保留当前 BlockView/Media/三条路径说法，删除过时 `img` 描述。
- 语言风格原则：沿用 `BlockView`、`BlockView SDK`、`Media`、`OtherFmtFileMedia`、`partition-format`、`partition-parse`、`filesystem-format`、`filesystem-mount` 等术语，首次出现写清职责；每条内容写清组件、动作、对象和结果，不使用无事实内容的形容词、套话或比喻词。

轮次级约束：

- 提交信息不写任何 `Co-Authored-By` 尾注；未经用户明确要求不推送。
- 每个可独立验证的子步骤完成后，先更新 `docs/progress/YYYY-MM-DD.md`，再提交对应改动；当前待办文件只保留未完成工作，完成后删除。
- 先完成 BlockView 命名/ABI 3 与最小用户态路径，再扩展文件系统格式和交互命令；不因新增需求改变已确定的 Media 边界。
