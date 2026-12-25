# VDI 验证记录

本文记录 `yumedisk-img.vdi` 插件的验证结论和未完成项。格式语义、能力与已知限制见 [VDI 插件](../projects/mkfs/vdi.md)。

## 1. 已完成验证

- `mkfs` 可新建并格式化 `VDI`
- VDI 插件测试可重新打开并读取 `VDI`，覆盖动态盘、固定盘、UUID、safe repair、discard、compact、resize 和 journal 恢复
- 首轮 safe repair 正样本已验证通过：
  - `zero-image-uuid`
  - `zero-modify-uuid`
  - `base-linkage-dirty`
  - `fixed-block-map-dirty`
- 首轮高风险坏图样本已验证为拒绝打开：
  - `dup-block-entry`
  - `out-of-range-block-entry`
  - `truncated-host`
  - `offset-layout-dirty`
- `blocks_allocated` 相关样本当前统一表现为打开前检查失败，而不是 repair 成功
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

- `yumedisk-img.vdi` 插件：负责显式安全修复
- `VirtualBox`：负责严格消费验证
- `DiskGenius`：只作为容错读取观察参考

## 3. 当前状态

`VDI` 的基础创建、打开、读写、flush、UUID、discard、compact 已打通；dynamic/fixed 两条主路径已打通；safe repair 首批能力已实现；高风险坏图拒绝范围已确定。

仍未完成：

- `blocks_allocated` 相关 safe repair 还存在统一打开检查缺口
- 父盘链、快照链、多文件等非当前范围能力仍未接入

在当前范围内，`VDI` 已经作为 `yumedisk-img.vdi` 插件进入使用和后续增量迭代阶段。
