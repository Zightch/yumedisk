# VDI 验证记录

本文记录 `yumedisk-img.vdi` 插件的验证结论和未完成项。格式语义、能力与已知限制见 [VDI 插件](../projects/mkfs/vdi.md)。

## 1. 已完成验证

- `mkfs` 可新建并格式化 `VDI`
- VDI 插件测试可重新打开并读取 `VDI`，覆盖动态盘、固定盘、UUID、safe repair 检查/修复与 `img_open_result` 状态、discard、compact、resize 和 journal/未提交尾部恢复
- safe repair 正样本在普通打开（不带 `SAFE_REPAIR`）下返回 `LAYOUT_ERROR + REPAIRABLE` 且文件不变，只读 `SAFE_REPAIR` 返回 `UNSUPPORTED + REPAIRABLE`，可写 `SAFE_REPAIR` 修复后返回 `OK + CLEAN`：
  - `zero-image-uuid`
  - `zero-modify-uuid`
  - `base-linkage-dirty`
  - `fixed-block-map-dirty`
- 首轮高风险坏图样本在普通打开和带 `SAFE_REPAIR` 时均拒绝为 `LAYOUT_ERROR + UNREPAIRABLE` 且不写文件：
  - `dup-block-entry`
  - `out-of-range-block-entry`
  - `truncated-host`
  - `offset-layout-dirty`
- `blocks_allocated` 与实际块表不一致在载入块表阶段失败，统一返回 `LAYOUT_ERROR + UNREPAIRABLE`，不进入 safe repair
- VM Debian 使用 VirtualBox 7.2.24 的 `vboximg-mount` 验证：
  - `--list` 正确读取动态 VDI 的 GPT/MBR 分区起止扇区和类型
  - FUSE 挂载后 `vol0` 通过 `fsck.fat`（FAT16、FAT32）、`fsck.exfat`（exFAT）和 `ntfsfix -n`（NTFS）检查
  - `--guest-filesystem` 可识别 FAT16 并暴露空的 `fs0` 根目录
  - VDI 逻辑扇区固定为 512 字节；公开打开参数中的 `sector_size` 非 0 且非 512 时返回 `UNSUPPORTED`，避免生成外部工具无法解析的 4096 字节扇区分区表

## 2. 外部工具观察

- `VirtualBox` / `vboximg-mount`
  - 当前应视为严格消费者
  - `vboximg-mount --list` 与挂载后的 `vol0` 可验证分区表和 FAT/exFAT/NTFS 文件系统
  - 对受损 `VDI` 直接打开失败
  - 适合验证“修复后是否重新被严格消费者接受”
- `DiskGenius`
  - 当前疑似具备一定的内存态容错读取能力
  - 但不能直接等价为“已对原文件完成落盘修复”

因此当前验证分工固定为：

- `yumedisk-img.vdi` 插件：可写 `SAFE_REPAIR` 打开时执行显式安全修复，普通打开只检测并返回 `REPAIRABLE` / `UNREPAIRABLE`
- `VirtualBox`：负责严格消费验证
- `DiskGenius`：只作为容错读取观察参考

## 3. 当前状态

`VDI` 的基础创建、打开、读写、flush、UUID、discard、compact、逻辑容量调整、journal 恢复和 safe repair 已打通；`NORMAL`、`FIXED`、`DIFF` 三种镜像类型已支持；父盘链、写时复制和差分盘管理已接入；高风险坏图拒绝范围已确定。

2026-12-25 标准兼容与父子盘验证结果：

- 标准布局：
  - 384 字节头（VDI 1.1）和 400 字节头（VDI 1.1+）镜像均可打开、写入、flush 和重新打开
  - `offset_bmap = 0x200`、`offset_data = 0x200 + 512` 的 QEMU 风格布局可打开、写入和重新打开
  - `offset_bmap = 4096`、`offset_data = 4608` 的非 1 MiB 对齐布局可打开、写入和重新打开
  - `header_size = 399`、未按 512 对齐的 `offset_bmap`、块表与数据区重叠、超出范围的 `block_size` 返回 `LAYOUT_ERROR`
- 镜像类型：
  - `NORMAL`、`FIXED`、`DIFF` 可打开；`UNDO` 和未知类型返回 `UNSUPPORTED`；`DIFF` 盘 `uuidLinkage` 为零返回 `LAYOUT_ERROR`
- 差分盘读取与写时复制：
  - `FREE` 块读父盘，`ZERO` 块读零，已分配块读子盘
  - 整块写零把 `FREE` 块设为 `ZERO` 且不增加分配计数；整块写非零分配新块
  - 部分写、部分 `fill_range`、部分写零和部分零填充均复制父盘数据并保留修改区间外的父盘内容
  - 重新打开后数据、分配计数和块表项保持
  - 子盘写入前后父盘文件字节一致
- 父盘链与错误：
  - 三级链（基础盘 -> 子盘 -> 孙盘）和共用同一父盘的两个子盘读取结果正确
  - 父盘文件删除后打开返回 `NOT_FOUND`；父盘 UUID 不存在返回 `NOT_FOUND`
  - 父盘 `uuidModify` 不匹配返回 `LAYOUT_ERROR`；子盘 `uuidParentModify` 为零时按 `uuidCreate` 匹配并成功打开
  - 多个匹配候选返回 `LAYOUT_ERROR`；父子盘成环返回 `LAYOUT_ERROR`；父子盘容量或 block size 不一致返回 `LAYOUT_ERROR`
- 差分盘创建：
  - 通过父盘路径创建时沿用父盘容量和 block size，可省略容量参数；创建后可直接读取父盘
  - 通过父盘 UUID 创建可挂接同目录已有父盘；父盘不存在时创建成功，打开返回 `NOT_FOUND`
  - 基础盘创建传入父盘选项返回 `INVALID_ARGUMENT`；`DIFF` 盘没有父盘信息返回 `INVALID_ARGUMENT`；`UNDO` 创建返回 `UNSUPPORTED`
- 修复保护：
  - `DIFF` 盘执行 `VDI_REPAIR_ALL_SAFE` 和 `VDI_REPAIR_CLEAR_BASE_LINKAGE` 均不清除 `uuidLinkage` / `uuidParentModify`
  - `DIFF` 盘 `uuidCreate` 为零时 safe repair 补新 UUID 并保留父盘 UUID
  - 基础盘 `VDI_REPAIR_CLEAR_BASE_LINKAGE` 仍清除 linkage（沿用原测试）
- 差分盘 discard 和 compact：
  - 整块 discard 已分配块和 `FREE` 块都转 `ZERO`，丢弃后读零且不回退父盘
  - 部分 discard `FREE` 块复制父盘并清零区间；`ZERO` 块部分 discard 不分配
  - compact 把全零块转 `ZERO`，把与父盘相同的块转 `FREE`，保留不同块，打包并收缩宿主文件
  - 子盘 discard / compact 前后父盘文件字节一致；重新打开后块表项和内容保持
  - 差分盘 journal 前滚恢复后 `ZERO` / `FREE` 块表项、分配计数、宿主文件大小和父盘关系保持
- 差分盘 resize：
  - 扩容和缩容返回 `UNSUPPORTED`，容量、数据和父盘文件不变；相同容量返回 `OK`
- 基础盘回归：
  - 动态盘、固定盘、自定义 block size / block_extra、UUID、safe repair、discard、compact、resize、read-only 和 journal 恢复测试全部通过

构建与测试（2026-12-25，Windows）：

```bash
# MinGW GCC 13.1.0，CMake 3.28.1，Ninja，Release
cmake --build mkfs/build-verify
(cd mkfs/build-verify && ctest --output-on-failure)

# MSVC 19.44.35229.0，Visual Studio 17 2022，x64，Release
cmake --build tmp/mkfs-msvc --config Release
(cd tmp/mkfs-msvc && ctest -C Release --output-on-failure)
```

- MinGW：CTest 4/4 通过（`mkfs-raw-tests`、`mkfs-vdi-tests`、`mkfs-loader-tests`、`mkfs-cli-tests`）
- MSVC：CTest 4/4 通过（同上）
- Linux GCC 10.2.1 / CMake 3.18.4：构建通过，CTest 4/4 通过（同上）
- 外部样本：`qemu-img create -f vdi` 生成的 VDI 可被插件打开并格式化；VirtualBox 7.2.24 `VBoxManage createmedium --diffparent` 生成的差分盘可被插件打开并按写时复制写入
- 主代理验收补修：打开块大小范围按 VirtualBox 标准为 128 KiB 到 128 MiB，新建范围为 512 KiB 到 8 MiB；差分盘缺少父盘时读取未分配块返回 `NOT_FOUND`

仍未完成：

- `blocks_allocated` 不一致的镜像在载入块表阶段失败，统一归 `LAYOUT_ERROR + UNREPAIRABLE`，不做安全修复
- `UNDO` 镜像类型返回 `UNSUPPORTED`，不实现快照写回
- Split2G 或多文件 extent 不在 VDI 支持范围；需要单盘多 extent 时使用 VMDK
- 父盘与子盘打开时必须位于同一目录；插件不在目录树中递归搜索父盘

在当前范围内，`VDI` 已经作为 `yumedisk-img.vdi` 插件进入使用和后续增量迭代阶段。
