# 驱动内核组件测试范围

本文说明 `YumeDiskSCSI`、`YumeDiskKMDF` transport 和 `AppKernel` 三个内核组件的测试规则。与驱动协作的其他模块不在本文范围。

## 不补自动化测试

这三个组件短期不补自动化测试，也不按[测试覆盖原则](../../development/development-principles.md#7-测试覆盖原则)要求检查测试覆盖。这是已决定规则，不是待补缺口。

原因是这三个组件的故障集中在驱动栈、IRP 生命周期、跨进程命令超时和卸载顺序上；自动化测试搭不出与 VM 相同的超时和并发窗口。

- 后续审计不得把这三个组件“没有测试工程”登记为缺口，也不派补测试任务。
- 修复仍要给出复现步骤和手工回归结果，写进活动验收；不为了满足覆盖率新增测试工程。
- 例外只覆盖这三个组件。与驱动协作的 `BackendRust`、`network-core`、`cache` 以及其他模块仍按测试覆盖原则补测。

## 回归方式

回归使用 VM 手工用例，按 [Windows 驱动问题排查笔记](../../validation/Windows驱动问题排查笔记.md) §3.14 的排查路径与验收项执行。事故窗口见该节 `:660-700`，覆盖关闭卡死、0x139 列表损坏和关闭消息 IRP 生命周期；那里的复现步骤、诊断手段和验收数据就是本组件的回归依据。

## 产品数据路径回归

`Layer2SlotProbe` 直接对 miniport 提交用户态缓冲，验证不到 KMDF proxy 的地址替换。
凡是改动 `READ_BATCH` / `WRITE_BATCH` 的 ack、slot 描述符或缓冲所有权，VM 回归必须
同时覆盖产品路径，不能只跑直连端点：

- 在 `vm_win11` 上通过 `AppKernel -> YumeDiskKMDF -> YumeDiskSCSI` 挂载网络盘，
  `cache` 开、关各一次；
- 确认 2 GiB NTFS 镜像出现分区和盘符，直接读 LBA 0 成功；
- 写一个不小于 64 MiB 的文件并读回，SHA-256 一致；
- 再跑一次 `Layer2SlotProbe` 作为直连端点对照。

第二轮审计给 ack 指针加 `ProbeForRead` / `ProbeForWrite` 时，Layer2 的用户态地址
能通过，但产品路径上 KMDF proxy 填入的是内核地址，所有 ack 以
`STATUS_INVALID_USER_BUFFER` 失败，网络盘读不出分区。此后这类改动只通过一个端点
不算验证完成。指针地址空间的契约见
[ACK 中的宿主指针](../../protocols/driver-app/io-lifecycle.md#ack-中的宿主指针)。
