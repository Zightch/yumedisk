# 组件版本约定

`YUMEDISK_COMPONENT_VERSION_BE` 定义在 `windows/shared/yumedisk_proto.h`，当前值是 `0.1.2.3`。

## 修改规则

- 没有用户明确要求修改 `YUMEDISK_COMPONENT_VERSION_BE` 时，保持当前值不变。
- 共享协议结构或字段发生变化，不构成升版理由；继续用当前版本构建、安装和测试。
- 需要升版时，等用户明确指示，再改 `windows/shared/yumedisk_proto.h`，并同步更新文档里的版本号。

当前优化主线里 app、KMDF 和 SCSI 由同一棵树构建，三者的版本号保持一致。

## ABI 与同版本前提

- 项目规定驱动与 `AppKernel` 同版本：宿主（含 `BackendRust`）必须用同一棵树的
  `appkernel.h` 重编译，不承诺旧二进制与新 DLL 的 `AK_DISK_OPS` 布局兼容。
- 当前是 `0.1.2.3` 开发阶段：`AK_DISK_OPS` 增删回调时直接改结构，不写 ABI 尺寸/
  版本字段，也不因此 bump `YUMEDISK_COMPONENT_VERSION_BE`。
- 正式发布后才需要讨论跨版本 ABI 校验；在那之前，版本不匹配的表现是未定义行为，
  不提供运行时拒绝。

## 版本展示与校验

- 客户端（rust-cli / tauri-client）只展示三行：客户端版本（`alpha6.x`）、
  `AppKernel` 版本、驱动版本。驱动版本以 `KMDF` 为准，不单独展示 `SCSI`。
- `SCSI` 是子设备，没有子设备时版本未知；不提供查询入口，也不缓存。
- 每次 `CreateDisk` 都由 `KMDF` 校验子适配器上报的 `SCSI` 版本，与
  `YUMEDISK_COMPONENT_VERSION_BE` 不相等时建盘失败，错误原因 `scsi版本不匹配`
  （`STATUS_REVISION_MISMATCH`）。

## 客户端与安装包版本

客户端「关于」页显示的版本号与安装包版本号属于同一个发布版本，当前均为 `alpha6.5`：

- 客户端：`windows/tauri-client/src/entities/appInfo/model.ts` 中的 `CLIENT_VERSION`
- 安装包：`windows/setup/config.txt` 的 `version`（构建时用于产物文件名和安装程序版本）

两者始终同步更新：改一处时必须把另一处改成相同的字符串。版本号目前按字符串保存，
例如 `alpha6.5`，不按点分十进制整数存储。`img SDK` 的包版本跟随 `CLIENT_VERSION`；
`AppKernel SDK` 跟随组件版本 `YUMEDISK_COMPONENT_VERSION_BE`。ByteIO 只维护独立的
`BYTEIO_ABI_VERSION`，由使用它的 SDK 记录该 ABI 版本。

修改条件与 `YUMEDISK_COMPONENT_VERSION_BE` 相同：没有用户明确要求升级到某个版本时，
两处都保持当前值不变。
