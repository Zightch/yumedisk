# VMDK 格式插件分阶段实现

## 目标要求

- 在 `mkfs` 自包含插件架构下新增第一方 `yumedisk-img.vmdk` 插件，输出 `yumedisk-img.vmdk.dll/.so`。
- 常规可用范围：`monolithicSparse` 基础盘、descriptor + FLAT/SPARSE 多 extent（`monolithicFlat`、`twoGbMaxExtentSparse`、`twoGbMaxExtentFlat`）、父子差分盘（hint/CID 与 VirtualBox DDB UUID 两条父链、只读父盘、写时复制）。
- 内部结构按 VMDK 领域模型设计，不照搬 VDI 文件拆分；可参考 VDI 的错误边界、创建事务、只读父盘和测试组织。
- 阶段末尾具备校验/安全修复、能力边界识别、discard/compact/resize 的明确行为。
- `mkfs`、`rust-cli`、`tauri-client` 通过格式插件机制自动加载 VMDK，不维护内置格式枚举。

## 当前现状

- `yumedisk-img.raw`、`yumedisk-img.vdi` 已实现，`img-host` 负责按可执行文件目录加载。
- `VMDK` 阶段 1（`monolithicSparse`）、阶段 2（独立 descriptor + FLAT/SPARSE 多 extent）、阶段 3（父子差分盘：hint/CID 与 VirtualBox DDB UUID 父链、只读父盘、COW、子盘创建内部 API）、阶段 4（完整校验与单副本 `SAFE_REPAIR`、`zeroed_grain` 内部 opt-in、能力边界）、阶段 5（内部 discard/compact、`monolithicSparse`/`monolithicFlat` 基础盘 resize）已实现；待主代理在 Debian 11 做阶段 3/4/5 外部互操作验收。
- VM Debian 已部署 QEMU 5.2、VirtualBox 7.2.24、libvmdk、libguestfs 等外部验证工具。

## 工作内容

按以下阶段顺序实施，每阶段完成由主代理验收后再进入下一阶段：

1. **阶段 1：monolithicSparse 基础盘**
   - 建立 VMDK 插件组件、CMake 目标、插件入口和测试目标。
   - 实现 VMDK4 sparse 头、GD/GT、默认 64 KiB grain、内嵌 descriptor 创建/解析。
   - 支持公开 ABI 创建/打开/读写/fill/flush/close、基础校验、错误映射和测试。
   - 接入 `mkfs` 测试与 `img-host` 第一方插件构建/复制（同步现有插件列表测试）。
2. **阶段 2：descriptor + FLAT/SPARSE 多 extent**
   - 独立 descriptor 文本解析/生成；支持 `monolithicFlat`、`twoGbMaxExtentSparse`、`twoGbMaxExtentFlat`。
   - 多 extent 逻辑拼接、跨 extent/grain 边界读写、创建命名/清理、路径安全校验。
   - 外部 QEMU/VirtualBox 产物交叉打开与读写。
3. **阶段 3：父子差分盘**
   - 解析 `parentFileNameHint` + `parentCID` 与 VirtualBox DDB UUID 两种父链。
   - 父链只读、多级链、唯一匹配、环/容量/CID 错误检测；子盘创建内部 API。
   - 写时复制、未分配块读父、部分写复制父 grain、父盘不被修改、CID 语义。
4. **阶段 4：完整校验、修复与能力边界**
   - 完整 GD/GT/GTE 校验、冗余副本一致性检查、可证明的单副本 `SAFE_REPAIR`。
   - `zeroed_grain`（版本 2 / GTE=1）内部 opt-in；`streamOptimized`、COWD、seSparse 等能力边界明确。
   - 负向坏图样本与外部样本兼容验证。
5. **阶段 5：discard/compact/resize**
   - 按 VMDK sparse 语义实现内部 discard/compact（基础盘与差分盘，显式零/父回退边界）。
   - 实现受限 resize（优先 monolithicSparse 基础盘；flat/split 与差分盘按能力返回明确结果）。
   - 外部工具核验分配变化、数据一致性、重新打开和 `qemu-img check`。

## 实现细节

- 采用 VMDK 领域模块：descriptor、extent（flat/sparse/zero）、sparse grain/GD/GT、逻辑盘 I/O 分发、parent/COW、创建事务、校验修复与内部 `vmdk_api.h`；不要求与 VDI 文件一一对应。
- 外部插件 ABI 记录现状：公开 `img_instance` + 嵌入 `byteio`（当前 ABI 2）；内部扩展能力放 `vmdk_api.h`，不进入公开 SDK。
- 公开 `open` 默认创建 `monolithicSparse` 基础盘；多 extent/差分创建走内部 API，打开已有任意支持类型由 `open` 自动识别。
- 读写和元数据更新遵循 VMDK 顺序：先数据后元数据，冗余 GD/GT 可检查修复，不引入非标准 journal。
- 所有新建目标排他创建；失败只清理本次创建的文件；校验失败不得截断已有镜像。
- 父盘始终只读，差分盘未分配块回退父盘，显式零不得误回退父盘。

## 测试工作

- 每阶段补 `mkfs/tests/vmdk_tests.cpp` 对应正向/负向用例；构建 MinGW、MSVC 与 Linux 测试。
- 每阶段由主代理在 VM Debian 用 `qemu-img`、`qemu-io`、`qemu-nbd`、`VBoxManage`、`vmdkinfo` 等做跨实现验证。
- 阶段 1：qemu-img info/check/map、qemu-io 读写、VBox/vmdkinfo 识别。
- 阶段 2：multi-extent 跨文件边界读写、QEMU/VBox 生成样本互读。
- 阶段 3：QEMU/QEMU backing file 与 VBox 差分样本、父盘哈希不变、COW 数据一致性。
- 阶段 4：坏 descriptor/header/GD/GT/截断/重复等负样本；SAFE_REPAIR 单副本恢复。
- 阶段 5：discard/compact 分配变化与数据一致、resize 边界、外部工具复核。

## 开发原则

- 极简核心：按阶段只实现当前需要的 VMDK 能力，不预建无关抽象。
- 激进更新：直接按 VMDK 目标模型实现，不背负旧实现或兼容层。
- 单一来源：descriptor、extent、sparse grain、parent link 状态各只有一个持有者。
- 边界检查：路径、descriptor、header、GD/GT、CID/UUID、容量、对齐在入口集中校验。
- 结构重构与层次依赖：按 VMDK 领域分层，不照搬 VDI 文件结构。
- 删除优先：删除无效/重复实现，不保留过渡代码。
- 测试覆盖：覆盖边界、故障、父子链、并发/只读和外部互操作。
- 文档跟随实现：阶段完成后同步 `docs/projects/mkfs/vdi.md` 对应 VMDK 文档、SDK 说明和进度。
- 语言风格：面向用户直白，保持现有项目中文文档风格。
