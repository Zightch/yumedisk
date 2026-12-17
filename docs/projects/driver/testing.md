# 驱动内核组件测试范围

本文说明 `YumeDiskSCSI`、`YumeDiskKMDF` transport 和 `AppKernel` 三个内核组件的测试规则。与驱动协作的其他模块不在本文范围。

## 不补 VM 自动化测试

这三个组件短期不补 VM 自动化测试，也不按[测试覆盖原则](../../development/development-principles.md#7-测试覆盖原则)要求检查覆盖率。这是已决定规则，不是待补缺口。

原因是这三个组件的故障集中在驱动栈、IRP 生命周期、跨进程命令超时和卸载顺序上；VM 自动化测试搭不出与手工相同的超时和并发窗口。

- 后续审计不得把这三个组件“没有 VM 自动化测试”登记为缺口，也不派补 VM 自动化测试的任务。
- 修复仍要给出复现步骤和手工回归结果，写进活动验收；不为了满足覆盖率新增 VM 测试工程。
- 例外只覆盖这三个组件。与驱动协作的 `BackendRust`、`network-core`、`cache` 以及其他模块仍按测试覆盖原则补测。

不依赖驱动栈的纯逻辑允许有 in-process 单元测试，目前是 `AppKernelWriteEventTest`（写事件终态、失败后分片结算）和 `AppKernelTuningTest`（批槽收缩、回升与退避），随 `ctest` 运行。`AppKernelLifecycleTest` 需要装好 KMDF 与 SCSI 驱动，在 VM 上手工运行，不注册进 `ctest`。这些单元测试不改变上面的规则，也不作为覆盖率门槛。

## 回归方式

回归使用 VM 手工用例，覆盖关闭卡死、`0x139` 列表损坏和关闭消息 IRP 生命周期。关闭与移除路径至少执行：

- `rm devid=1` 返回，AppKernel 的读/写/ack/event worker 全部退出，磁盘消失；
- 带盘正常退出、带盘强杀、无盘强杀都不残留盘、不残留进程、不蓝屏；
- 看门狗路径：`NtSuspendProcess` 冻结宿主超过 10 s 后目标盘从系统移除、会话不可用，恢复后宿主报 `broken`。

卡住时用阶段文件定位：`BackendRust` 在 `AkRemoveDisk` 前后、`AkDiskStopWorkersAndDrain` 每个 join 前后写阶段文件；驱动在 `YD_TRACE` 构建下把关闭、`RemoveDisk` / `CancelSlot` 等诊断点追加到 `C:\yumetrace.log`（默认编译关闭）。蓝屏转储用 `cdb` 看 `BUGCHECK_CODE`、`FAILURE_BUCKET_ID` 和 `STACK_TEXT`。2026-11-20 的事故过程与验收数据归档在 [Windows 驱动问题排查笔记](../../tmp/archive/2026-12-03-windows-driver-troubleshooting/Windows驱动问题排查笔记.md#314-会话关闭卡死0x139-列表损坏与访问违例2026-11-20)。

## 关闭路径 fail-fast 验证

关闭路径的承诺、`I1`-`I10` 和失败语义以
[关闭承诺、安全不变式与审计基线](../../protocols/driver-app/close-invariants.md) 为准。
2026-12-03 起 abandon 已删除；2026-12-06 起 debug 预算、关闭故障快照和故障注入也一并
删除。现在**所有构建的关闭语义一致**：等到 owner 结清，失败表现为硬挂。驱动不提供
debug-only 断言；关闭是否收干净以各模块的聚合位与计数为准。

- **正常矩阵**：cache 开/关、压缩开/关各跑挂载→64 MiB 写读校验→`rm`→退出。
- **Driver Verifier**：Special Pool、Pool Tracking、Force IRQL Checking、Deadlock
  Detection，加 WDF Verifier；正常路径至少 200 轮挂载/卸载，每项注入至少 20 轮。
- **SCSI sweep 残留**：当前没有残留断言（历史设计里有 `0xE2, 'YDCS'`，未实现）。
  构造残留需要临时改动或调试器；以聚合位与计数判断是否收干净。
- **release 硬挂确认**：只在可丢弃/有快照的 VM 上做一次，确认控制设备打不开、App
  退不掉、重启卡住、需要断电；不允许把它作为常规回归项。
- bugcheck/重启后如果控制接口打不开（`0xC0000225`，但设备实例仍在），先重新用
  `devtidy install --package-root ...` 安装驱动包，再判断；测试机的服务/控制集状态
  不要当成驱动回归。
- dump 解码：先看 `BUGCHECK_CODE`/`FAILURE_BUCKET_ID`；当前没有 `0xE2, 'YDCS'` 断言，
  不要按它去找参数。

## 现场判读

先按四层定位：`App` 是否打开 `YumeDiskKMDF` 并持续预投 slot；`KMDF` 是否持有子设备 PDO/控制端点并把 slot transport 到对应 `YumeDiskSCSI` 子适配器；`SCSI` 是否把系统 SRB 挂到该单元的读/写队列并完成首个 probe read；系统存储栈是否把盘枚举成 `Get-Disk` 可见。

- 主要观测点：`ct` / `rm` / `debug_snapshot` / `debug_scsi`，KMDF 的 `K:*` / `S:*` 诊断点（`CtlTrace`），SCSI 的 `CTL:*` / `RB:sub` / `RB:fill` / `WR:q` / `WR:fill` / `WR:copy` / `MD:serve` 诊断点（`YD_TRACE` 构建下的 `C:\yumetrace.log`），以及事件查看器的 `disk 153`、`storport 129`。
- `backend_read_slot_completions = 0` 且 `posting_read_slots` 长时间非 0：首个 probe read 没有回到系统，先查 KMDF 是否在 WDF 请求线程里同步等待下层 storage stack，不要先改 SCSI 队列。
- `pending_reads` / `posted_read_slots` 卡住并伴随 `1117`：先看最近是否发生 reset、remove、session cleanup 或 `Ctrl+C`；这条链路上的 `1117` 通常是取消语义，不是介质错误。
- 压力测试前先确认驱动不是调试日志版；热路径 `DbgPrint` 会让吞吐从数百 MB/s 掉到几十 MB/s。
- `diskspd` 直接压 `\\.\PhysicalDriveN` 可能报 `Error getting file size`，优先使用 `#N` 目标，并先确认盘已经出现在 `Get-Disk`。

## 系统弹出与盘属性排查

盘身份、设备能力位、`EjectPending` 与 `StopResponse` 的协议约定见 [I/O 与生命周期](../../protocols/driver-app/io-lifecycle.md#系统弹出与-staging-接管)；这里只保留现场排查步骤。

- 先看 KMDF 根总线（`ROOT\YumeDiskKMDF`）和该盘的子适配器（`YUMEDISK\SCSIADAPTER\...&<DiskHandle>-<generation>`）的 `DEVPKEY_Device_Capabilities`、`DEVPKEY_Device_RemovalPolicy` 和 `DEVPKEY_Device_SafeRemovalRequired`，确认系统把设备识别为可安全删除、移除策略符合预期。每块盘一个子适配器，不要按固定的 `ROOT\SCSIADAPTER\0000` 找设备。
- 默认移除策略应为“快速删除”：磁盘子设备的 `DEVPKEY_Device_DriverInfPath` 应指向已发布的 `yumediskdisk.inf`（不是 inbox `disk.inf`），`DEVPKEY_Device_RemovalPolicy = 3`。策略包只在安装时放进 DriverStore，不需要安装阶段存在 SCSI 设备节点；新磁盘子设备首次枚举时由 PnP 按硬件 ID `SCSI\DiskZightch_YumeDisk________` 自动绑定。若落到 `disk.inf`（值为 `2`），先核对 INQUIRY 生成的硬件 ID 与 `YumeDiskDisk.inf`、`driver-setup-core` 清理 ID 是否一致。
- 再确认驱动收到了 `START STOP UNIT(LoEj=1)`，以及应用是否按当前 attempt 回了 `StopResponse`；事件字段和 ack 语义以 I/O 与生命周期为准。
- 判读基线：卷上仍有打开的文件句柄时，`CM_Request_Device_Eject` 返回 `CR=23 / REMOVE_VETOED`、设备保留；无占用时 `IOCTL_STORAGE_EJECT_MEDIA` 毫秒级成功、devnode 被移除。这两条是系统行为，不是驱动缺陷。

## 产品数据路径回归

`Layer2SlotProbe` 直接对 miniport 提交用户态缓冲，验证不到 KMDF proxy 的地址替换。
凡是改动 `READ_BATCH` / `WRITE_BATCH` 的 ack、slot 描述符或缓冲所有权，VM 回归必须
同时覆盖产品路径，不能只跑直连端点：

- 在 `vm_win11` 上通过 `AppKernel -> YumeDiskKMDF -> YumeDiskSCSI` 挂载网络盘，
  `cache` 开、关各一次；
- 确认 2 GiB NTFS 镜像出现分区和盘符，直接读 LBA 0 成功；
- 写一个不小于 64 MiB 的文件并读回，SHA-256 一致；
- 再跑一次 `Layer2SlotProbe` 作为直连端点对照。

历史上给 ack 指针加 `ProbeForRead` / `ProbeForWrite` 时，直连端点通过而产品路径全部以
`STATUS_INVALID_USER_BUFFER` 失败；此后这类改动只通过一个端点不算验证完成。ack 指针在
结算时已经可用，不需要校验，也不要把“补地址校验”当成改动方向。契约见
[ACK 中的宿主指针](../../protocols/driver-app/io-lifecycle.md#ack-中的宿主指针)。

## 驱动加载被 Code 39 拦截

Windows Driver Policy 进入强制模式后会把旧交叉签名驱动视为未签名：设备管理器报 Code 39（`CM_PROB_DRIVER_FAILED_LOAD`），Kernel-PnP 事件 219 状态 `0xC000026C`，代码完整性日志 3077 的 Policy ID 为 `{8F9CB695-5D48-48D6-A329-7202B44607E3}`。先用 `CiTool.exe -lp` 确认“Microsoft Windows Driver Policy”是“当前强制执行: true”。

开发机/测试机运行 [`windows/shared/Remove-WindowsDriverPolicy.ps1`](../../../windows/shared/Remove-WindowsDriverPolicy.ps1)（默认演练，`-Apply` 才备份并删除，删除后重启）临时解除。脚本只解除本机内核信任限制，对外分发仍须 Partner Center attestation 或 WHQL 签名。

## VM 200 轮与 rust-cli test 命令

`rust-cli` 的 `test` 命令负责编排本地/驱动项；它不是内核自动化测试工程，不改变本文
开头“三个内核组件不补自动化测试”的规则。

日常回归按单项耗时收缩轮次：要等会话关闭或 PnP 收尾的慢项（`session-close`、
`system-eject`、`close-remove-race`）用 `rounds=20`（单项约 1–5 分钟）；建删、
并发建删这类很快的项仍可用 200。全量 200 轮只在没有主线任务、发布前或专门查 BUG
时跑。表里的次数是全量口径。

| 项 | 命令 | 次数 | 判据 |
| --- | --- | --- | --- |
| 正常建删 | `test normal-200 rounds=200` | 200 | 0 错误、无句柄/线程增长 |
| 固定 devid 复用 | `test devid-reuse-200 rounds=200 devid=1` | 200 | 旧 owner/实例号不残留 |
| 会话关闭重开 | `test session-close-200 rounds=200` | 200 | 盘清空、可重开、无残留 |
| 并发建删 | `test concurrency-add-remove threads=8 rounds=500` | 8×500 | 无 UAF、无重复释放 |
| 同 devid 建盘竞争 | `test create-race threads=8 devid=1 rounds=200` | 8×200 | 每轮只有一个胜者 |
| 同盘并发删除 | `test remove-race threads=8 rounds=200` | 8×200 | 一个 `Ok(Some)`，其余 `Ok(None)` |
| close/remove 竞争 | `test close-remove-race rounds=200` | 200 | 不出现部分释放、不硬挂 |
| 系统弹出 | `test system-eject-200 rounds=200`（管理员运行 `rust-cli`） | 200 | 每轮建盘→`START STOP UNIT(LoEj=1)`→系统移除→本地收尾；按客户端 devid 轮转避开上一轮 PnP 节点尚未消失的窗口；`errors=0`、无残留 |
| 外部 I/O + 删除/弹出 | `test hold name_prefix=ydtest` + 管理员裸设备读写 | 20 | 在途写、安全删除/冷拔、worker 停止 |
| 强杀/看门狗 | `test hold` + 强杀/`NtSuspendProcess` | 20 | 盘移除、会话 broken、无残留进程 |

外部 I/O 由管理员脚本按 friendly name 找到 `\.\PhysicalDriveN`，用
`FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH` 做对齐 4K 的写读校验；同一时间
触发 `rm`、Explorer 弹出或 `test stop`。只允许在可丢弃 VM 上执行。

`system-eject-200` 需要管理员权限：它按 INQUIRY 的 `Zightch/YumeDisk` 身份找到物理盘，
直接下发 `START STOP UNIT(LoEj=1)`，和资源管理器“弹出”落到驱动的是同一条两段路径（排空、
`StopRequest`、应用 ack、系统移除）。非管理员运行会在第一轮报
`cannot open physical drives; run rust-cli as administrator`。

每项分 debug + Driver Verifier（Special Pool、Pool Tracking、Force IRQL、Deadlock
Detection）和 release；release 硬挂只在可丢弃 VM 上做一次。跑测试前 `diag start`，
结束后 `diag stop`；失败收集 YDDR session、`test status`、`C:\yumetrace.log`（`YD_TRACE` 构建）
和 bugcheck/dump。`test stop` 超时只报告并保留线程，不强制退出。
