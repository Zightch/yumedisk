# 组件版本约定

`YUMEDISK_COMPONENT_VERSION_BE` 定义在 `windows/shared/yumedisk_proto.h`，当前值是 `0.1.2.0`。

## 修改规则

- 没有用户明确要求修改 `YUMEDISK_COMPONENT_VERSION_BE` 时，保持当前值不变。
- 共享协议结构或字段发生变化，不构成升版理由；继续用当前版本构建、安装和测试。
- 需要升版时，等用户明确指示，再改 `windows/shared/yumedisk_proto.h`，并同步更新文档里的版本号。

当前优化主线里 app、KMDF 和 SCSI 由同一棵树构建，三者的版本号保持一致。
