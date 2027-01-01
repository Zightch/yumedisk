# QCOW2 格式插件分阶段实现（仅 v3）

## 目标要求

- 在 `mkfs` 自包含插件架构下新增第一方 `yumedisk-img.qcow2` 插件，输出 `yumedisk-img.qcow2.dll/.so`。
- **只实现 QCOW2 v3（compat=1.1）**：v2 和旧 QCOW v1 明确返回 `UNSUPPORTED`，不做兼容分支、不做降级输出。
- 内部结构按 QCOW2 自身领域模型设计：Header、HeaderExtension、ClusterGeometry、L1/L2、ClusterDescriptor、RefcountTable/Block、BackingReference、Snapshot/Bitmap 等，不照搬 VDI/VMDK 的模块拆分。
- 公开 `img_instance` ABI 记录现状（当前 ABI 2）；QCOW2 专项能力保留在插件内部 API 和测试中，不进入公开 SDK。
- 按阶段推进，每阶段由主代理验证后再进入下一阶段；外部验证工具、样本和 QCOW2 测试虚拟机已准备在 VM Debian。

## 参考文档

- 完整调研报告：`docs/tmp/qcow2-research.md`（格式布局、核验边界、外部验证命令和来源引用）。
- 项目结构与公共 ABI：`mkfs/include/img/`、`mkfs/CMakeLists.txt`、`mkfs/formats/common/`、`docs/projects/mkfs/`。

## 分阶段计划

1. **阶段 1：v3 standalone 基础盘与数据面**
   - v3 header（112 字节，大端），三个 feature mask 为 0，`refcount_order=4`（16-bit），`compression_type=0`，显式 END 扩展。
   - Cluster geometry：512 B–2 MiB 的 2 的幂，默认 64 KiB；容量上限、L1 表上限、refcount table 上限和所有 checked arithmetic。
   - 创建：standalone 动态基础盘，不分配 L2/data；header + refcount table/block + L1；元数据布局固定点自洽；排他创建、失败清理、预存在文件保护。
   - 打开已有 v3 standalone：严格校验 header、header 扩展、feature mask、L1/L2、refcount table/block、cluster 引用和边界；拒绝 v1/v2、backing、snapshot、bitmap、compression、encryption、extL2、external data、lazy refcounts、dirty/corrupt。
   - 数据面：`read_at` / `write_at` / `fill_range` / `flush` / `close`；未分配 cluster 读零；写时分配 L2、数据 cluster 并维护 refcount；部分写保留簇内旧数据；共享 cluster 使用 COW；`READ_ONLY` 拒绝写入；`resize` 暂返回 `UNSUPPORTED`。
   - 错误模型：未知/不支持 feature 与损坏元数据分开映射；写前校验，失败不留下半更新状态。
   - 集成：新增插件 CMake 目标、`img-host/build.rs` 复制、`img-host` 测试、`mkfs` loader/CLI 测试与文档；按项目现有测试模式更新插件列表断言。
2. **阶段 2：v3 数据语义完善与容量管理**
   - v3 zero cluster 语义（读零、写零优化、部分/整 cluster zero）、discard、空闲 cluster 回收。
   - `resize` 扩容/缩容（受 L1/refcount 上限和文件大小约束）；`preallocation` 按需要评估。
   - 完整元数据校验增强（refcount 一致性、重叠、保留位）与能力边界；明确不自动修复损坏镜像。
3. **阶段 3：backing file 链与外部快照**
   - 读取 backing 链、只读父盘、COW 回退；backing format 扩展解析。
   - 内部创建 overlay API；严格路径策略：相对路径、同目录/目录树约束、拒绝绝对路径/盘符/UNC/protocol/`..` 逃逸/环/深度超限。
4. **阶段 4：v3 进阶能力（按需求逐项评估）**
   - disk-only 内部快照（不生成 VM state）、bitmaps、压缩（先只读/解压上限，后评估写入）、extL2、external data file、更宽 refcount、lazy refcounts。
   - 每项单独评审边界和外部工具兼容性；不默认启用。
5. **明确不纳入**
   - QCOW v1、QCOW2 v2 兼容输出、旧 AES-CBC、插件内 LUKS 密钥管理、自动修复任意损坏镜像、自动跟随不可信 backing/external data 路径、VM state 快照、QEMU live block jobs、宿主文件系统 `nocow`。

## 当前阶段（阶段 1）实现细节要求

- 文件名/模块由实现子代理按 QCOW2 领域自行组织（建议：header、cluster/refcount、l1/l2、disk/io、create/open、调用公共文件封装），不要复制 `mkfs/formats/vdi/` 或 `mkfs/formats/vmdk/` 的结构。
- 公共文件操作复用 `mkfs/formats/common/`；32/64 位大端读写集中在一个内部模块，所有布局计算统一使用 checked arithmetic。
- 公开创建默认参数：v3 standalone 动态盘、cluster 64 KiB、16-bit refcount、无 feature、显式 END；内部 `qcow2_api.h` 可提供 cluster_size 等选项供测试/后续阶段使用（不进入公开 SDK）。
- 外部 QEMU 生成的 v3 默认镜像可能带有 feature name table 扩展，文件尾部可能不是 cluster 整数倍；打开路径必须按规范边界处理，不能误判为损坏。打开时只跳过/保留合法未知扩展，不据此改变能力判断。
- 所有不支持的 v3 特性必须在打开或写入前明确返回错误，不能静默忽略或误写。
- 测试需要覆盖：创建布局、header/扩展解析、feature 拒绝、L1/L2/refcount 校验、未分配读零、分配写/部分写/跨 cluster 写、COW/refcount、fill/flush/重开、只读、越界/溢出/截断/损坏/预存在文件保护、内部选项校验，以及 `mkfs` CLI 和 `img-host` 集成测试。
- 阶段 1 完成后至少通过：MinGW CTest、MSVC CTest、Linux CTest；主代理会再在 VM Debian 上用 QEMU 5.2、`qcowinfo`、`guestfish` 验证，并在 Windows 上用 QEMU 10.1 复核。
- 不修改 `mkfs/formats/vdi/` 和 `mkfs/formats/vmdk/`；不提交/推送，改动留在工作区供主代理验收。

## 开发原则

- 极简核心与删除优先：只实现阶段 1 需要的能力，不预建未使用的 snapshot/bitmap/compression 抽象。
- 单一来源：header 编解码、cluster 几何、大端读写、checked arithmetic、refcount 计算、feature 判定各自只有一个实现。
- 边界检查集中：header/扩展/L1/L2/refcount 校验、所有乘加溢出、路径/容量限制在入口和解析层集中完成。
- fail-closed：未知 incompat、dirty/corrupt、损坏元数据和未支持 feature 明确拒绝；不自动修复、不静默降级。
- 测试覆盖：每项能力有正向和负向用例；所有对外行为用测试锁定。
