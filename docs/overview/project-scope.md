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

### 3.3 控制入口和 SCSI 入口分离

用户态宿主不直接枚举或打开 `GUID_DEVINTERFACE_STORAGEPORT`。`YumeDiskKMDF` 对外提供固定的控制入口，并在内核中通过 `QueryScsiInfo` 等私有命令确认目标 `YumeDiskSCSI` miniport；兼容性只按组件版本是否相等判定。

### 3.4 数据面只有一条链路

最终数据面只允许 app-owned slot queue。数据面命令与结构见 [command-set](../protocols/driver-app/command-set.md)。

可写文件盘的 section 直通不新增第二套数据面协议：它按 SRB 服务，没有 slot、ack 或 adapter 级队列；dense 盘仍走同一条 slot/ack 链路，只是 ack 里带指针。

### 3.5 状态归属唯一

- `YumeDiskKMDF` 只拥有 session、watchdog、miniport handle 和 App request 生命周期。
- `YumeDiskSCSI` 最终只拥有 per-target posted slots、pending reads/writes、eventId 和 SRB completion。
- 用户态宿主最终只拥有介质、配置和盘运行时状态；`AppKernel` 负责 per-disk workers、queue depth、`READ_BATCH` 和 `WRITE_BATCH` / `WRITE_ACK_BATCH` flush。

不要回到 adapter 级共享数据面队列，也不要让多盘共享 App 全局 worker pool。

### 3.5.1 介质直通的两条路径

`YumeDiskSCSI` 不持有锁定的整段介质视图，只允许在两种情形下直接访问介质：

- 可写文件盘：`RawFileMedia` 把文件建成 section，`YumeDiskSCSI` 用
  `MmMapViewInSystemSpace` 映射成保持 pageable 的系统空间视图，由该盘的 PASSIVE_LEVEL
  media worker 按每笔 SRB 锁页拷贝。
- dense 内存盘：不提供 section，AppKernel 在 ack 里给出 DIRECT 指针，微端口在结算这笔
  ack 时拷贝。

只读文件盘不共享 section，也不建文件映射、不提供 `source_ptr`；读仍走 `READ_BATCH` 的
宿主复制路径（`AkDiskCopyReadData` -> `read_bytes` -> `read_locked` 文件句柄），
ack 不带 `PayloadVa`，由 `PayloadOffset` 指向本批 payload 缓冲，写被 SCSI 只读标志拒绝；
未按扇区对齐的文件、稀疏盘和网络盘同样走 `AppKernel` 数据面的批量路径。
介质指针、租约和 staging 仍由 `AppKernel` 持有，`YumeDiskSCSI` 不打开文件、
不建网络连接，也不持有介质生命周期。实现细节见 [architecture](../protocols/driver-app/architecture.md)
的介质直通说明。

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

组件链固定为：

```text
tauri-client / rust-cli
  -> BackendRust
  -> AppKernel
  -> YumeDiskKMDF
  -> YumeDiskSCSI
  -> Windows storage stack
```

会话建立、读写路径、取消和清理的逐步流程见 [io-lifecycle](../protocols/driver-app/io-lifecycle.md)；分层、设备发现和版本兼容见 [architecture](../protocols/driver-app/architecture.md)。

## 5. 交付结果

项目完成后应具备以下结果：

- 宿主可以打开会话，并动态创建和删除多个虚拟盘。
- 系统可将这些虚拟盘识别为普通数据盘。
- 读写路径由 App-owned slot queue 主导。
- 宿主退出后虚拟盘立即消失，pending I/O 被失败完成或取消。
- 多盘按多 Target 方式暴露，不使用多 LUN 方案。
