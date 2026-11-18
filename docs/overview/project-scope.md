# 项目概述

## 1. 项目目标

YumeDisk 要实现一个由用户态宿主主导的数据盘型虚拟磁盘系统。Windows 看到的是 `YumeDiskSCSI` 暴露的 Storport SCSI target；实际存储介质、读写一致性策略和磁盘生命周期由用户态宿主负责。

驱动与用户态数据面内核的长期分工由三层组成：

- `AppKernel`：用户态数据面内核，负责会话、slot、ACK、事件和 per-disk worker 运行时。
- `YumeDiskKMDF`：控制驱动，负责自定义设备接口、单会话、watchdog、file cleanup 和 App direct I/O buffer 到 miniport 的 transport。
- `YumeDiskSCSI`：Storport miniport，负责 SCSI 枚举、系统 READ/WRITE SRB、per-target 队列和原始 SRB completion。

当前仓内宿主主线是：

- `windows/tauri-client`
- `windows/BackendRust`
- `AppKernel`
- `YumeDiskKMDF`
- `YumeDiskSCSI`

辅助宿主/工具线包括：

- `windows/rust-cli`
- `mkfs/`

其中 `mkfs/` 是独立的离线镜像格式化工具，不参与运行期 `YumeDiskKMDF -> YumeDiskSCSI -> AppKernel` 会话链路。

文档只使用当前组件名和当前目录结构。

最终目标不是传统内核自包含 ramdisk，而是 App-owned media 架构：

```text
Windows storage stack
  -> YumeDiskSCSI per-target READ/WRITE queue
  -> YumeDiskKMDF session/direct-I/O slot transport
  -> AppKernel per-disk runtime
  -> host-owned medium and config
```

## 2. 使用范围

该系统只面向以下场景：

- 普通数据盘。
- 应用软件直接读写的数据卷。
- 测试型、专用型、受控环境中的虚拟存储。

不支持以下场景：

- 系统盘。
- 启动盘。
- 分页盘。
- 依赖用户态回包才能维持系统稳定的核心卷。

## 3. 设计原则

### 3.1 App 不在线即无盘

只要没有有效用户态会话，`YumeDiskSCSI` 就不暴露任何数据盘。宿主正常退出、异常退出、heartbeat 超时或 KMDF file cleanup 都要走到同一结果：清盘、取消 pending slot、失败完成 pending SRB。

这条约束覆盖所有承载 `SCSI/KMDF` 介质面的 App，不只针对当前某一个宿主实现。只要某个 App 持有介质对象、承接 `AppKernel` 数据面，或负责持续打开 `YumeDiskKMDF` 控制会话并定时喂 watchdog，它就只能是常驻进程。

命令行、桌面端和调试宿主都只能在常驻宿主进程内部提供命令入口。承载介质面的主体不能设计成一次启动、做完命令就退出的子命令模型：进程一退出，介质面就消失，`KMDF` 会话和 watchdog 随之失效，系统侧读写请求会找不到可操作的介质。

### 3.2 启动即自检与自修复

驱动侧长期目标要求宿主在启动前完成环境检查：

- 检查 `YumeDiskKMDF` 和 `YumeDiskSCSI` 驱动包。
- 检查两个 Root/devnode 设备实例是否存在且唯一。
- 缺失时安装驱动包并创建设备实例。
- 重复时删除多余实例。
- 最后只打开 `YumeDiskKMDF` 自定义设备接口。

补充说明：

- 这是驱动侧和宿主侧的长期目标。
- 当前桌面主线已经具备“只打开 `YumeDiskKMDF` 控制接口”和版本校验能力。
- 当前桌面主线尚不包含驱动包安装和 devnode 创建/去重。

### 3.3 控制入口和 SCSI 入口分离

用户态宿主不直接枚举或打开 `GUID_DEVINTERFACE_STORAGEPORT`。`YumeDiskKMDF` 对外提供固定的控制入口，并在内核中通过 `QueryScsiInfo` 等私有命令确认目标 `YumeDiskSCSI` miniport；兼容性只按组件版本是否相等判定。

### 3.4 数据面只有一条链路

最终数据面只允许 app-owned slot queue：

- `READ_BATCH`
- `WRITE_BATCH`
- `WRITE_ACK_BATCH`
- `POST_EVENT_SLOT` / `SUBMIT_EVENT_SLOT`

旧 `WAIT_EVENT -> inline data -> READ_REPLY/WRITE_ACK` 模型和逐槽读命令只作为历史基线和故障排查背景，不再作为目标实现。

### 3.5 状态归属唯一

- `YumeDiskKMDF` 只拥有 session、watchdog、miniport handle 和 App request 生命周期。
- `YumeDiskSCSI` 最终只拥有 per-target posted slots、pending reads/writes、eventId 和 SRB completion。
- 用户态宿主最终只拥有介质、配置和盘运行时状态；`AppKernel` 负责 per-disk workers、queue depth、`READ_BATCH` 和 `WRITE_BATCH` / `WRITE_ACK_BATCH` flush。

不要回到 adapter 级共享数据面队列，也不要让多盘共享 App 全局 worker pool。

### 3.5.1 denseMem 直通例外

denseMem 的共享 section 由 App 在创建盘时建立并锁定。`YumeDiskSCSI` 持有这段已锁定视图的 MDL，在
`HwStartIo` 的提交者线程直接读写媒体并完成 SRB。这是唯一允许驱动直接访问介质的路径。

约束：

- 只对 denseMem 生效；文件盘、稀疏盘和网络盘仍走 `AppKernel` 和宿主 `Media` 数据面；
- `YumeDiskSCSI` 不打开文件、不建网络连接、不持有介质配置或介质生命周期；
- `AppKernel` 仍是介质指针、租约和 staging 的所有者；
- 直通不可用时回到 `READ_BATCH` / `WRITE_BATCH` 数据面。

### 3.6 驱动不做 LBA overlap 一致性

读写在驱动层完全并发处理。驱动不做 LBA overlap 检测、不做读写排序；重叠区间的一致性由 App 自己负责。

### 3.7 系统侧与应用侧的职责分层

系统侧（Windows 存储栈和 `YumeDiskSCSI` / `YumeDiskKMDF` / `AppKernel` 数据面）只保证一件事：
系统自己持有的脏数据尽快交给应用。系统不负责远端持久化，也不负责应用缓存的落盘。

应用侧拥有介质、客户端缓存、写回、重试和诊断。两层的语义互相独立：

- 设备向系统声明没有写缓存（`MODE SENSE(0x08)` 报 `WCE = 0`，并拒绝 `MODE SELECT`
  重新打开）时，系统不会把写留在自己手里。这不要求应用关闭自己的缓存：设备写缓存和
  应用缓存是两层的配置。
- 快速删除和安全删除表达的是同一个意思：系统侧不留脏数据、写入尽快交给应用；
  拔出时不需要额外 flush。应用是否要 flush 自己的缓存，由应用决定。
- `WRITE` SRB 在应用接受并回 ack 时完成，驱动不追远端，也不检查应用是否真正落盘；
  ack 之后的写入结果完全由应用负责。

安全删除在本项目里的定义是：系统侧把已经产生的写全部交给应用，应用对每一笔写完成
ack；之后这些写在应用缓存、远端和物理介质上的最终结果由应用决定。它不是“数据已经
写到远端”的承诺，也不是跨层的持久化保证。

判断一个行为属于哪一层是讨论的前提。系统的保证、应用的保证和远端存储的保证是三件事，
不合并成一个跨层承诺，也不要求一层去同步另一层的状态。

这条原则是 §1 的 app-owned media 架构在缓存和生命周期上的直接推论。

### 3.8 事件/通知/请求驱动，不靠轮询

组件之间的状态变化通过事件、通知或显式请求传递。需要等待结果时用事件、信号量或
等待对象，不用周期性查询驱动、文件系统或其它组件来推测状态。

例外只有两类，并且要在代码注释里写明原因：

- 硬件或协议本身只提供轮询接口；
- 测量和诊断探针。

这条约束适用于驱动、`AppKernel`、`BackendRust` 和 `tauri-client`，不改变
[`docs/development/development-principles.md`](../development/development-principles.md)
的条目。

## 4. 运行流程

### 4.1 启动阶段

1. 宿主准备会话配置和盘运行时状态。
2. `AppKernel` 枚举并打开 `YumeDiskKMDF` 自定义设备接口。
3. `YumeDiskKMDF` 创建唯一 active session。
4. `YumeDiskKMDF` 打开同会话生命周期的 `YumeDiskSCSI` miniport handle，并通过 `QueryScsiInfo` 确认目标。
5. `AppKernel` 开始 heartbeat。

当前桌面主线中，这条链路表现为：

1. `tauri-client` 恢复 `.yumedisk/client.json`
2. `BackendRust` 恢复 `DiskRuntimeStore`
3. `BackendRust` 调用 `AppKernel::AkOpen`
4. `AppKernel` 通过 `YumeDiskKMDF` 建立会话

### 4.2 创建磁盘

1. 宿主请求创建目标 `TargetId`。
2. `AppKernel` 为该盘创建 runtime 并启动独立 worker 组。
3. `YumeDiskKMDF` 将短控制命令代理给 `YumeDiskSCSI`。
4. `YumeDiskSCSI` 标记 target present 并通知总线变化。
5. `AppKernel` 持续预投 read/write slots。

### 4.3 正常读路径

1. Windows 向 `YumeDiskSCSI` 发起 READ SRB。
2. `YumeDiskSCSI` 分配 `eventId`，把请求挂入该 target 的 `PendingReadsByEventId`。
3. `YumeDiskSCSI` 消费一个 posted read slot，填写 `eventId/lba/count`，经 `YumeDiskKMDF` 完成给 App。
4. `AppKernel` 调用宿主介质读视图读取数据。
5. `AppKernel` 通过 `READ_BATCH` 把上一批的 ack 和本批读槽一起回送给驱动。
6. `YumeDiskSCSI` 将数据复制到原始 SRB buffer 并完成 READ SRB。

### 4.4 正常写路径

1. Windows 向 `YumeDiskSCSI` 发起 WRITE SRB。
2. `YumeDiskSCSI` 分配 `eventId`，按 write slot 容量拆成 `seq/totalSeq` fragment。
3. `YumeDiskSCSI` 消费 posted write slots，把 fragment 数据填入 App slot。
4. `AppKernel` 调用宿主暂存写入当前 fragment。
5. `AppKernel` 在下一批 `WRITE_BATCH` 请求里携带 ack，或用独立的 `WRITE_ACK_BATCH` 落账。
6. `YumeDiskSCSI` 用 bitmap 记录 ACK；全部 fragment 落账后完成原始 WRITE SRB。

### 4.5 退出与清理

1. 宿主正常关闭、异常退出、heartbeat 超时或 KMDF file cleanup 触发 session close。
2. `YumeDiskKMDF` 向 `YumeDiskSCSI` 发送 `RemoveAllDisks | SessionClose`。
3. `YumeDiskSCSI` 清盘，取消 pending slots，失败完成 pending SRB。
4. `YumeDiskKMDF` drain in-flight slot transport，关闭 miniport handle，并锁定该 file object 后续 IOCTL。

## 5. 交付结果

项目完成后应具备以下结果：

- 宿主可以打开会话，并动态创建和删除多个虚拟盘。
- 系统可将这些虚拟盘识别为普通数据盘。
- 读写路径由 App-owned slot queue 主导。
- 宿主退出后虚拟盘立即消失，pending I/O 被失败完成或取消。
- 多盘按多 Target 方式暴露，不使用多 LUN 方案。
- `Q1T1 / Q8 / Q32` 压测不再出现 100% 无读写假死、盘被误判死亡、会话残留或多盘全局串扰。
