# AppKernel 设计文档

本文档定义 `AppKernel` 的目标分层、状态归属、写路径和并发约束。

宿主接入、导出 ABI、结构体布局和逐函数调用语义见
[AppKernel-SDK文档](./AppKernel-SDK文档.md) 与
[include/appkernel.h](./include/appkernel.h)。本文不重复头文件里的 ABI 表。

当前 `AppKernel` 已经作为独立用户态数据面内核实现；当前主宿主由 `BackendRust` 直接承接，
`rust-cli` 和 `tauri-client` 通过 `BackendRust` 接入。本文件描述必须长期保持的唯一分层，
不是历史草案。

## 1. 目标

`AppKernel` 的职责只有一件事：把用户态数据面从业务宿主里剥出来，形成一个只负责
`KMDF` 会话、per-disk slot runtime、ACK 和线程调度的纯 `C` 内核，并以 `DLL` 形式存在。

用户态分层固定为：

1. 业务宿主层
2. `AppKernel`
3. `YumeDiskKMDF`
4. `YumeDiskSCSI`

其中：

- 当前业务宿主主线由 `BackendRust + tauri-client` 承载。
- `AppKernel` 是唯一用户态数据面内核。
- 不保留“宿主直连驱动实现”和“`AppKernel` 实现”双轨长期并存。

## 2. 分层与职责

### 2.1 业务宿主层

业务宿主层负责：

- 单实例。
- 驱动包安装、自修复、devnode 收敛。
- 介质对象创建与销毁。
- 介质和暂存层管理。
- 对外可见读视图实现。
- 写暂存提交与丢弃。
- 系统弹出时的 staging 接管：在 `on_event` 内取走 staging 并返回接管结果。
- LBA overlap 一致性策略。
- CLI、服务控制、压测辅助。

业务宿主层不负责：

- `READ_BATCH` / `WRITE_BATCH` 预投。
- `WRITE_BATCH` piggyback 写 ack 的携带与回送。
- per-disk 数据面线程管理。
- `KMDF` 控制会话细节。

### 2.2 AppKernel

`AppKernel` 负责：

- 打开、维护、关闭 `YumeDiskKMDF` 会话。
- 内部 heartbeat（固定 1 秒）。
- 短控制命令转发。
- 为每个盘创建独立 runtime。
- 槽路径为每个盘维护 read workers 和 write workers；页交付盘不启动数据面 worker。
- 预投 `READ_BATCH` 和 `WRITE_BATCH`（仅槽路径）。
- 从 read batch 完成事件取到读请求后调用业务宿主 `read_bytes` 或 `read_source`，
  在下一批 `READ_BATCH` 里回送 ack。
- 收到 write slot 后按 fragment 选择 `write_target` 直写或 `stage_write` 暂存，
  把 ack 放进该 worker 下一批 `WRITE_BATCH` 的请求体回送；写批空闲时发零槽
  `WRITE_BATCH` 冲刷未满批。
- 根据 `WRITE_BATCH_RESULT` 的逐项 `AckStatus` 2 bit 码识别 ack 协议失败：
  `2`（无效）记协议失败，`0`（已结算）、`1`（事件已不在）不收口 staging。
  写事件的最终状态由驱动的 `Closed[]` 给出。收到终态后停止准入该事件的新分片，
  等已准入分片全部返回，再在锁外调用一次 `write_event_finished`。宿主按 `Status`
  提交或回滚 staging。移除时未获终态的记录随盘释放。
- 维护会话级事件通道，向业务宿主报告写最终状态和运行结果。
- 在会话事件线程上同步调用 `on_event`；建盘 `Starting` 窗口缓存的事件在 `AkCreateDisk`
  线程上、`DiskOnline` 之后交付。`StopRequest` 回调之前先处理完写 worker
  上已经完成的批结果（含 `Closed[]`），在截止时间内由 AppKernel 统一回
  `StopResponse`；`DeviceRemoved` 回调返回后完成 retire 和 `DiskRemoved` 应答。
- 暴露 session/disk 的状态快照和统计快照。

`AppKernel` 不负责：

- 持有介质字节。
- 持有介质锁。
- 解释系统取消语义给业务层。
- 枚举系统设备路径。
- 驱动安装与设备实例修复。
- CLI 与 benchmark 控制。

### 2.3 YumeDiskKMDF / YumeDiskSCSI

驱动侧职责固定为：

- `YumeDiskKMDF` 管理会话、子设备、传输、建盘扇区对齐和弹出待答记录，负责紧急事件优先级、截止时间及应答裁决。
- `YumeDiskSCSI` 管理单元、系统 SRB、数据批、取消与排水。每次弹出分配 attempt，等 KMDF 返回裁决后结算自己的作业。
- 内部协议版本为 `0.1.2.2`，三端一起升级；控制端点没有独立版本号，行为契约只由 `VersionBe` 决定。公开 AK 接口不变。共享头固定关键布局，
  包括 `CREATE_DISK` 的偏移 12、`CONFIGURE_UNIT` 的反向入口和事件偏移 16 的截止时间。
  输入长度等于消息头加有效载荷，输出容量单独传递。短响应核对命令、事务、盘号、会话和长度，
  初次查询返回新会话号。`CancelSlot` 成功时返回零字节。事件返回完整单条记录，批完成字节数等于投递容量。

`AppKernel` 不能把驱动侧职责重新抬回用户态。

## 3. 单一来源

状态归属固定如下：

- `KMDF session` 生命周期：只在 `AppKernel session` 内。
- per-disk worker、slot 运行态：只在 `AppKernel disk runtime` 内。
- 介质、暂存层、叠加读视图和介质锁：只在业务宿主 disk object 内。
- 设备实例收敛：只在业务宿主控制层内。
- 系统请求取消最终判定：只在 `YumeDiskSCSI` 内。
- 系统弹出的 attempt 编号：只在 `YumeDiskSCSI` 内分配和校验；`AppKernel` 把它放进
  `AK_DISK_EVENT.Flags` 并在 `StopResponse` 里原样回送，宿主只读、不参与编号。
- 弹出接管的宿主侧收尾：只在宿主 `on_event` 内转移自身 staging 并返回
  `AK_EVENT_RESULT` 的路径上；`StopResponse` 由 AppKernel 在回调返回且尚未到期时统一发送。

禁止出现：

- `AppKernel` 再持有一份 `medium`。
- 业务宿主再镜像一份 slot runtime。
- 业务宿主和 `AppKernel` 同时维护 pending ACK 状态。
- 业务宿主自己再包一层外部数据面线程池。
- 宿主重新实现一套 attempt 编号或按旧 attempt 重试 ack。

## 4. 对外模型

### 4.1 句柄模型

`AppKernel` 只暴露两个 `UINT32` 句柄：

- `AK_SESSION_HANDLE`
- `AK_DISK_HANDLE`

业务宿主只能通过这两个句柄和 `AppKernel` 导出的 `C ABI` 交互，不允许直接穿透到底层
`DeviceIoControl`。导出函数、结构体字段和状态码的准确列表以公开头文件为准。

两个句柄都不是对象指针，而是进程内的 32 位 id；`0` 永远无效：

- 会话和盘各有一张固定容量的句柄表，把“bit31 类型位 + 16 位代际 + 15 位索引”的 id
  映射到内部 `AK_SESSION` / `AK_DISK` 对象。索引 0 保留，两类句柄可用槽分别为 63 和
  1023；索引会复用，代际每次 retire 递增，到 `0xFFFF` 后再 retire 就烧掉该槽而不是
  回绕，因此旧句柄不会 ABA 到新对象。
- 所有句柄入口先 lookup+pin：找到且未 retire 才递增引用计数。retire 之后 lookup
  返回 `AK_STATUS_NOT_FOUND`；`0` 返回 `AK_STATUS_INVALID_PARAMETER`。
- 盘句柄误传给 session API（或反之）在对应句柄表里查不到，返回 `AK_STATUS_NOT_FOUND`。
- 盘注册后 `Handle` 保持不变。拆盘时先从会话盘表摘除，再撤销句柄表项。
  已有的盘引用仍可读取原句柄，`AkResponseDiskRemoved` 也使用这个值。
- 每个盘对象持有一份会话引用，直到最后一个盘引用归还、盘对象销毁。`AkClose`
  等所有引用归还后才释放会话，详见下文的并发规则。
- 当前只支持 x64。

### 4.2 事件模型

`AppKernel` 公开三条事件语义，不混用队列：

- `AK_RESPONSE`：宿主主动发起流程后的结果返回，只走 session response 队列。
- `AK_SESSION_NOTICE`：session 级异步通知，只走 session notice 队列；当前只有 `Broken`。

两个队列都是固定 64 条，不扩容。入队失败时会话立即置 `Broken`、清 `TransportReady`，
并尽力投递一条 `Broken` notice；未收到的生命周期响应不再补发。
- `AK_DISK_EVENT`：单盘级驱动主动事件，从**会话级**事件通道驱动→应用，按线协议记录里的
  `DiskHandle` 找到盘，通过 `AK_DISK_OPS.on_event` 同步交给宿主。

`AK_DISK_EVENT` 当前有两个有效类型：

- `AkDiskEventDeviceRemoved`：系统移除了该盘的设备，`Flags` 为 `0`。回调是句柄的
  最后一次使用，没有 ack；回调返回后 AppKernel 完成 retire 和 `DiskRemoved` 应答。
- `AkDiskEventStopRequest`：系统弹出已经排空在途写，驱动正在等 staging 接管。
  `Flags` 是本次接管的 attempt 号。宿主在回调内取走 staging 并返回 `AK_EVENT_RESULT`；
  AppKernel 在回调返回且尚未到期时向驱动回 `StopResponse`。

`on_event` 的返回值固定为三种：`AkEventHandled`、`AkEventNotHandled`、`AkEventFailed`。
只有 `Handled` 会回成功 ack；另外两种让弹出失败、设备与句柄保留。

盘级事件不进入 response 队列，也不进入 session notice 队列。系统移除收尾时
AppKernel 仍会入队 `AkResponseDiskRemoved`，那是拆除完成的应答；事件本身只走
`on_event` 回调，两者不是同一条通道。

### 4.3 版本准入

`AkOpen` 的固定准入顺序：

1. 打开 `YumeDiskKMDF` 控制设备。
2. 查询 `KMDF.VersionBe`。
3. 校验 `KMDF.VersionBe == AppKernel.VersionBe`。
4. 发送首次心跳并备齐事件通道资源。事件线程首次投递成功才进入 `Running`，无需等到第一条事件。
5. 启动心跳线程，分配会话句柄，发布前复核会话状态。打开失败回收资源并返回空句柄。

`AkOpen` 和 `AkQueryComponentVersions` 只解析一次当前已发布的首个控制接口，最多打开一次。
接口缺失或打开失败立即返回对应的 AK 状态，保留 Win32 原始错误。环境检查、安装和恢复由宿主负责。
设备初始化或旧会话关闭时，`ERROR_BUSY` 及兼容的 `ERROR_RETRY` 立即映射为
`AK_STATUS_DEVICE_BUSY`，不切换接口、不退避。当前宿主应报告会话打开失败；是否重试由宿主决定。
已有活跃会话或预约时返回 `AK_STATUS_SHARING_VIOLATION`。同版本查询在关句柄前显式结束空会话。

`AkClose` 的同步边界是宿主资源和在途请求。KMDF 会话排空后，未清理的子 PDO 仍让设备
保持 `Closing`，最后一个清理回调归还名额，无固定时长。新盘的传输提交、系统枚举和实际
读写分别验证。槽盘需先唤醒 worker 服务枚举读，不能用系统扫描结束作为建盘响应的前置条件。

在初始只有 0 号启动盘的测试虚拟机上运行 `AppKernelLifecycleTest --reopen`。子进程在空闲、
有在途批、页盘弹出和槽盘弹出时退出。父进程立刻双线程竞争，允许同时忙、最多一个成功。
仅测试宿主在忙时自行退避。另用 `--reopen-multi` 验证三盘退出、同号重建、随机标记读取和
首次写入读回；仅在同一非启动盘句柄的容量和新随机标记均匹配后写入。

关闭和电源回归仍限定在上述测试机。运行 `--multi` 比较三盘同步移除、显式关闭和宿主重开。
`--close-remove` 让关闭与单盘、整批移除竞争，检查日志中的 `in_flight`。
`--split-failure` 对带随机标记的槽盘写入 256 KiB，两个写 worker 分别延迟和拒绝同一笔写的分片。
检查系统写失败时延迟分片已经返回，且回滚回调只执行一次。
`--close-stop` 暂停宿主的弹出回调，验证关闭等待回调退出且旧应答无法弹出。
开启 `YUMEDISK_AK_PROBE=1` 并配置 `LogFn` 后，关闭日志按毫秒记录停止心跳、关闭命令、
取得独占锁、线程和盘清理、引用排空及最终释放。重开等待由测试宿主另计。

`--power` 创建带随机标记的页盘和只读槽盘。看到 `power ready` 后由外部控制器触发睡眠或虚拟机挂起。
恢复并核对系统事件或虚拟机状态后，在测试工作目录创建输出中指定的 `resume-<PID>` 空文件。
程序用原始句柄核对标记、页盘旧数据及新写入读回，跨过 10 秒心跳期限后检查同一会话、
心跳增长和命令错误，再关闭并重开。控制文件只用于同步，不能作为发生电源转换的证据。

**开发基线复测（2026-12-17，Windows 11 TEST，协议 0.1.2.2）**

- 基于 `e89a8512` 的工作区构建。x64 Release 文件的 SHA-256 前 16 位分别为 AK `2FD5771099EE80F4`、
  KMDF `68668DAD448FE0FB`、SCSI `37A3443D6228FA7E`。三端均通过 VS 2026 x64 和 ARM64 构建，
  两种架构下的 24 个结构、125 个字段、62 个常量比较一致。运行测试仅覆盖 x64。
- 7 项 CTest 各连续通过 25 次。首次事件槽投递被拒绝时，打开返回失败、句柄为零，资源计数恢复。
  最终构建的 `--split-failure` 和 `--eject-after-failure` 各通过 5 次独立建盘测试。
- `--handoff` 第三次弹出约 3000 ms 超时，第四次批准成功，旧应答未被采纳。
  三盘同步移除用时 5735 ms，显式关闭用时 84 ms，测试宿主在关闭返回约 3531 ms 后重新打开。
  在途建盘、移除、弹出遇关闭，异常退出重开，以及 25 轮并发等待者退出均通过。
  另一组测试间隔 1800 ms 重开时，三次均在 `AkOpen` 得到 `AK_STATUS_DEVICE_BUSY`。
- S1 恢复后用原句柄完成页盘读写和槽盘读取，同一会话心跳继续增长 11 次。系统日志可见
  Kernel-Power 42、107。另一次在弹出回调内发起 S1，回调在系统真正暂停前已经结束，
  不能据此证明请求跨过了系统睡眠。本机不支持 S3、S4 或 S0 低功耗待机。
- 用临时测试程序在 `StopRequest` 回调内通知宿主机执行 VMware `suspend hard`，再启动同一虚拟机。
  最终构建的回调前后墙钟相差 21753 ms，清醒时间相差 2377 ms。同一 attempt 只回调一次，
  弹出成功并收到移除应答。强制挂起只验证暂停期间的计时和恢复，不覆盖真实 D0 退出。
- 开发中另有两次早期裸写返回 Win32 21、零字节，未进入宿主写回调。没有自动重放。
  两组开启 ETW 的独立测试共 18 次未复现，不能把下文旧跟踪的归因直接套用到这两次失败。

**关闭和电源实测（2026-12-16，Windows 11 TEST，协议 0.1.2.2）**

- 在途建盘遇关闭返回 `DELETE_PENDING` 和空句柄。单盘移除与整批移除分别进入等待后，显式关闭均能唤醒它们。
  宿主在 `StopRequest` 回调中停留约 100 ms 时，关闭命令耗时 0.334 ms，线程及盘清理耗时 107.955 ms。
  弹出失败，关闭方在回调退出后才返回。
- 三轮三盘 `RemoveAll` 为 3672、4047、7125 ms，`AkClose` 为 12.005、14.490、48.057 ms（各自排序）。
  测试宿主每 50 ms 退避，关闭返回后 4141 至 5875 ms 获得新会话，含反复打开接口的开销。
  另一次只持有控制句柄且不发心跳的测试在 10245 ms 后能重开。以上均为样本，不能作为超时保证。
- `SetSuspendState` 触发 S1，系统记录 Kernel-Power 42 和 107。另用 VMware `suspend hard` 和 `start` 测试虚拟机挂起。
  两次都用原始句柄完成读写校验，心跳继续推进，关闭后能重开。此虚拟机无法覆盖 S3、S4 及 S0 低功耗待机。
- 槽盘 `--eject-after-failure` 连续 6 次独立建盘，5 次验证提交、延迟回滚、弹出顺序。另一次首写
  返回 Win32 21，0 字节，未进入 `stage_write`。该次未执行到弹出阶段，未自动重放。下文保留此前的 ETW 证据。

**新盘早期裸写诊断（2026-12-16，Windows 11 TEST，槽路径）**

初始仅有 0 号启动盘。新建 64 MiB、512 字节扇区的空白内存盘，在 1 MiB 处预置随机标记。
对同一非启动盘句柄核对容量、读回标记、检查 `IOCTL_DISK_IS_WRITABLE` 后，立即在 2 MiB
偏移交替写入 4 KiB、64 KiB、1 MiB 并读回。记录定位结果、写入长度和原始状态。不要自动重放写入。

| TEST 采集名 | 失败样本 | 观测 |
|---|---|---|
| YdFirstWrite35a44d5a | 原压测第 5 轮，第 7 笔正常写，4 KiB | 15:34:23.6910244 发起，15:34:23.6961516 完成 |
| YdFirstWrite290efd23 | 无注入对照第 4 轮，第 2 笔写，64 KiB | 15:37:09.3503039 发起，15:37:09.3512152 完成；定位成功，写入 0 字节 |

两次 `Microsoft-Windows-Kernel-File` 事件 16 与 24 按同一 IRP 和时间窗口配对，均返回
`STATUS_DEVICE_OFF_LINE (0x80000010)`。它和 `STATUS_DEVICE_NOT_READY (0xC00000A3)`
在 TEST 都映射为 Win32 21。期间 `Microsoft-Windows-Partition` 记录了 `PmRedirectRequest`
和 `PmUpdateLayoutEx`。目标端口的 StorPort 事件 201 显示探测和读请求成功，前一笔写可见
WRITE(10)，失败这笔未见对应写命令，也没有新的宿主写回调。失败后同句柄仍能读回标记。
现有证据指向进入微端口前的分区处理窗口；未证明具体返回状态的函数，也未证明布局更新是唯一触发条件。
`DiskOnline`、可写查询甚至一次成功写入都不能保证后续裸写一定成功。

`SCSI` 是 `KMDF` 建出来的子设备，没有子设备时版本未知，所以不在 `AkOpen` 阶段查询。
子适配器在 `HwInitialize` 结束时把 `VersionBe` 随启动状态上报给 `KMDF`；每次建盘由
`KMDF` 比对，不匹配就以 `STATUS_REVISION_MISMATCH` 让本次建盘失败，不缓存上一次的值。

版本格式是 `A.B.C.D` 四段十进制，每段范围 `0-255`，底层存储为大端序 `UINT32`。
版本同时代表二进制版本、协议版本和行为契约版本；兼容性只通过 `VersionBe` 相等判定，
不再额外引入 `Features`、`ProtocolVersion` 或其他能力位准入。

`AkQueryComponentVersions` 是与 session 无关的只读入口：它自开控制设备、查询
`KMDF`，查完关闭。`AppKernelVersionBe` 直接取本 DLL 的 `AK_VERSION_BE`；
驱动侧查询失败时对应字段保持 `0`。`SCSI` 版本不在这里查询。宿主展示层负责把原始
`UINT32` 格式化成点分十进制。

## 5. 关键参数与生命周期语义

精确的结构体布局和函数签名见 SDK 文档与公开头文件。这里只固定设计语义。

### 5.1 磁盘参数

- `ClientToken` 是应用侧的关联 token，只在 `AppKernel` 的应答和等待态里原样带回，不进入驱动线协议；盘在驱动侧只按 32 位不透明 `DiskHandle` 标识。
- `SectorSize` 是对系统暴露的逻辑扇区大小，`DiskSizeBytes` 必须按它对齐。KMDF 校验容量、扇区数与扇区大小一致，
  槽盘另查大槽至少一扇区、大槽及 64 KiB 小槽均为整扇区。页盘忽略槽大小。AK 保留除零、分配和缓冲区边界检查。
- `QueueDepth` 按盘解释，不与其他盘共享。
- `WriteSlotBytes` 决定每个写 worker 大槽批的单槽容量（`YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE`
  + 该值），不约束读缓冲区；读缓冲区从扇区大小起步，按事件实际长度增长。
- 一个 READ SRB 就是一个读事件、一个 fragment；读批的一个批里可以混有多个 SRB 的事件。
- `ReadWorkerCount` / `WriteWorkerCount` 只用于分摊该盘 `QueueDepth`，仅槽路径需要。
  写 worker 一次要等自己那一组写槽事件，所以 `ceil(QueueDepth / WriteWorkerCount)`
  不能超过 `MAXIMUM_WAIT_OBJECTS`（`64`）；读 worker 每批只等一个事件，不受这条约束。
- `AckBatchMaxRanges` 只要求非 `0`；`AppKernel` 不用它给写 ack 批定界。写 ack 随
  `WRITE_BATCH` 的请求体携带，驱动每批最多接受 `YUMEDISK_WRITE_BATCH_MAX_ACKS`（`64`）个 range。
  读写批分别按该上下文的最大槽数预留 ACK 空间，写大槽批只预留一项。
- `ReadOnly` 是建盘静态属性，由 `SCSI` 统一对系统宣告并拦截写请求。
- `PageDelivery` 选择数据面：`1` 表示驱动直接用 `MediaSection` 服务 I/O，`AppKernel`
  不启动数据面 worker、不投批、不产生数据面回调；`0` 表示槽路径，忽略 `MediaSection`。
- `MediaSection` 是介质页所在 section 的句柄。`PageDelivery=1` 时必须非 `0`；`KMDF` 在
  应用线程上下文解析、微端口映射同一批页，`DiskSizeBytes` 不能超过 section 实际大小。
  section 的生命周期必须覆盖整块盘，`AkRemoveDisk` 返回前不能关闭。页映射或锁页失败会让
  本次 `CREATE_DISK` 失败；不存在自动退回槽路径的降级（页交付盘没有数据面 worker）。
- `FriendlyName` 是 Windows 展示元数据；设置失败不影响建盘结果。

### 5.2 磁盘生命周期

建盘顺序固定为：

1. 创建 disk runtime。
2. 从句柄表分配 `AK_DISK_HANDLE`。
3. 把盘对象注册进会话盘表。会话 `Running` 已在 `AkCreateDisk` 入口检查。
4. 槽路径启动读写 worker。页交付使用 `MediaSection`，不启动读写 worker，也不分配
   worker 启停和写排空事件。
5. 只发送一次 `CREATE_DISK`，KMDF 完成 `PrepareReady` 提交后才回复成功。
   PDO 初始化失败按代次唤醒建盘方。等待启动上报与等待 `PrepareReady` 到达各有 30 秒内核兜底，关闭会主动唤醒。
   这两个上限只覆盖各自等待，PnP 回滚清理另计。AK 不探测驱动包，也不重试建盘。
   失败时按原状态回滚，不在会话生命周期锁内自动重发建盘命令。
6. 在 `PublishLock` 内把盘的 `Lifecycle` 从 `Starting` 置为 `Running`，唤醒槽路径的
   worker，写 `*out_disk`、入队 `AkResponseDiskOnline`，再依次交付缓存的 `StopRequest`
   和 `DeviceRemoved`。事件线程根据同一个 `Lifecycle` 决定是否缓存。

会话事件线程在 `AkOpen` 后就已经常驻；建盘不再创建每盘事件线程，事件通道由该线程
常驻投递 `event slot`。

`Starting` 窗口内到达的 `DeviceRemoved` / `StopRequest` 按盘缓存，不交付宿主；建盘
失败时缓存丢弃。一个盘的一次建盘事务最多两条：KMDF 会话对每个盘行只保留一条
`DeviceRemoved` 和一条 `StopRequest`，新的弹出 attempt 替换旧的未交付记录。事件线程
和建盘线程用同一把发布锁：事件线程要么把事件放进缓存，要么在发布后直接交付，所以
`*out_disk` 写入之前不会交付，写入之后到达的事件也不会漏掉。

`AkCreateDisk` 从“分配句柄”之前开始持有会话生命周期门的共享侧，一直到
`*out_disk` 写完才释放。会话 sweep / `AkClose` 取门的独占侧，因此它们看到的一定是
完整注册的盘，不会遇到“已注册但还在建”的对象。失败路径先停 worker、retire entry，
再释放对象资源；不会留下可 lookup 的句柄。

`AkRemoveDisk` 的固定语义：

1. lookup+pin 句柄；失效句柄直接返回 `NOT_FOUND`。
2. 取会话生命周期门的共享侧，检查会话是否已经 `Closed`。
3. 把盘置为 `Removing`；如果已经在 `Removing`，返回 `DEVICE_BUSY`，本次不碰对象；
   已经 `Closed` / 已 retire 时返回 `NOT_FOUND`。
4. 通知各 worker 停止投新 slot，但先不 join：`REMOVE_DISK` 需要 worker 把已提交的批
   走完，提前 join 会和驱动侧拆除互等。
5. 向驱动发送 `REMOVE_DISK`。
6. 利用驱动侧清理路径释放 pending read/write/event slot。
7. 停止并回收该盘 worker，关闭宿主回调闸门并等已登记回调（含必须执行的归还）返回。
8. 从会话盘表摘除并撤销句柄，置 `Closed`。最后一个引用归还后释放盘对象。
9. 入队 `AkResponseDiskRemoved`，`Status` 只作诊断。

没有“只收掉本地 runtime、不下发 `REMOVE_DISK`”的公开路径。盘已由系统移除时，
AppKernel 会先停数据面并排空已进入的宿主回调，再调用 `DeviceRemoved`；回调返回后
只剩 retire 和 `DiskRemoved` 应答，宿主不需要再调用
`AkRemoveDisk`；再次调用只会得到 `NOT_FOUND`。

`AkNotifyDiskDataChanged` 只接受仍处于 `Running` 的盘，只表达“底层内容已变”，同步下发
`YumeDiskCommandNotifyDataChanged`，不新增驱动→应用事件，也不引入 generic change kind。

### 5.3 系统弹出与 staging 接管

`YumeDiskSCSI` 按以下顺序处理弹出 SRB。

1. 在单元锁内置 `EjectPending`，阻止新写并递增 `StopAttempt`。弹出等页写和槽写计数归零、
   `WriteCloseList` 为空、携带终态的异步批完成回调全部返回。普通 `SYNCHRONIZE CACHE`
   只等页写归零和水位内的挂起写结算，不等待终态交付。
2. SCSI 在入队时根据 SRB 的 `TimeOutValue` 计算截止时间，预留 250 毫秒完成作业。排水最多 5 秒，
   等待宿主最多 3 秒，两段都受剩余时间约束。SRB 未给时间时仅使用各阶段上限。3 秒是本项目的策略。
3. 排水完成后，SCSI 工作线程在锁外同步调用 KMDF。KMDF 把 `StopRequest` 排在普通移除记录之前，
   紧急请求间先进先出。已交付的记录和已进入的宿主回调无法抢占。KMDF 用同一把会话锁核对盘、
   发布状态、已交付标记、attempt 和截止时间。过期、重复或不匹配的应答均被拒绝。
   系统睡眠或休眠时 KMDF 保留已受理的请求，暂停新请求。三层按清醒时间复核同一个截止时间，
   恢复后继续使用剩余额度。关闭和硬件释放仍可中止等待。SCSI 适配器实际停机后，旧代次不能提交弹出。
4. 批准、拒绝、处理失败、超时或拆除中止后，KMDF 在返回前摘除记录。SCSI 无需发送撤回命令。
   只有批准才继续移除。拒绝、处理失败和宿主超时都向系统报告介质禁止移除，保留设备。
   AK 等写 worker 的时间也受同一截止时间约束，排水前后和回执前都会检查是否过期。
   已经运行的宿主回调可以晚归，其结果作废。在回调返回前，同一事件线程无法处理后续请求。

`AppKernel` 把驱动事件转成 `AK_DISK_EVENT`，`Flags` 原样保留，在会话事件线程上同步
调用 `on_event`。建盘 `Starting` 窗口缓存的事件改在 `AkCreateDisk` 线程交付。
交付 `StopRequest` 前，事件线程发起新代次，等每个写 worker 检查并处理已经完成的批。
同步零槽冲刷返回的 `Closed[]` 由发起冲刷的 worker 处理，随后才能应答新代次。
微端口等待到批完成回调返回为止，AppKernel 只能处理当时已可见的完成结果。

手动联调用 `AppKernelLifecycleTest --eject-after-failure`。仅在初始只有 0 号启动盘的测试虚拟机运行。
用例核对新建 64 MiB 内存盘的容量和随机标记，完成一次写入和冲刷，再注入写失败并延迟回滚
450 毫秒。发起弹出时回滚必须尚未完成，宿主第一次收到 `StopRequest` 时必须已完成。
另用 `--handoff` 检查无效几何参数回滚、DIRECT 读源在无后续读时归还，以及同一块盘依次拒绝、
处理失败、超时、重新批准，最后仅产生一次移除应答。

宿主在回调内：

- 把自身 staging 的所有权转移给自己的媒体层（字节一直在宿主侧，AppKernel 不持有）；
- 返回 `AkEventHandled` / `AkEventNotHandled` / `AkEventFailed`。

有效期内，`Handled` 回成功，`NotHandled` 回拒绝，`Failed` 回处理失败。
宿主不再自己发应答，也不接触 attempt 编号；旧 attempt 的校验由驱动侧完成。
`StopRequest` 回调返回后句柄仍然有效，直到 `DeviceRemoved` 或显式 `AkRemoveDisk`。

## 6. 状态模型

`AppKernel` 把“当前状态”和“累计统计”分开：

- 状态只回答“现在是什么样”。
- 统计只回答“累计发生了多少事”。

生命周期状态固定为：

| 状态 | 含义 |
| --- | --- |
| `AkStateInit` | 对象刚创建，还没开始启动 |
| `AkStateStarting` | 正在打开 session 或正在建盘 |
| `AkStateRunning` | 当前对象处于正常运行态 |
| `AkStateRemoving` | 盘对象正在删盘收尾 |
| `AkStateClosing` | session 正在关闭收尾 |
| `AkStateClosed` | 对象已经关闭完成 |
| `AkStateBroken` | 运行时已经损坏，不能再继续信任 |

固定规则：

- session 状态包含 session 生命周期、session id、heartbeat/transport 运行位、盘数和最近错误。
- 盘状态包含生命周期、`DiskRuntimeId` 和最近错误。拆除阶段、剩余 worker 数和活动回调数
  由 `AkQueryDiskWaitState` 提供。
- 会话统计记录心跳、命令失败、协议失败、入队和丢弃次数。盘统计的读写投递数和读完成数
  按批计，写完成数按已处理的槽计。四个保留的 ACK 字段恒为零。
- state 里不放累计 counter，stats 里不放生命周期字段。
- 业务宿主拿 state 做决策，拿 stats 做观测和调试。

## 7. 写路径语义

读、写批均按仍在等槽的作业数报告积压。写作业全部分片已发或已终止即退出积压计数，
等待 ACK 的已发作业不参与。扩容时在当前槽数上增加按 worker 分摊的积压量，受每批容量限制。

写路径按 fragment 选择两条，不再保留单槽写路径：

- 直写：宿主通过 `write_target` 给出媒体地址，载荷留在写批缓冲里，由微端口在结算 ack
  时直接拷进媒体。
- 暂存：宿主给不出地址时通过 `stage_write` 收下载荷，等最终裁决后才落到介质。

完整顺序：

1. `AppKernel` 从 `WRITE_BATCH` 收到写槽。
2. 对该 fragment 调 `write_target`；成功就直接把目标地址放进 ack。
3. 给不出地址时调 `stage_write`，把整槽交给宿主暂存，并立即把 ack 放进该 worker
   下一批 `WRITE_BATCH` 的请求体。
4. 微端口在投递该批写槽前先结算这些 ack。
5. SCSI 首错停止派发。成功和失败都等已发分片全部结算、填槽与 DIRECT 拷贝退出，
   才把 `{EventId, Status}` 放入 `WRITE_BATCH_RESULT.Closed[]`。只有全部 seq 发出且成功才可提交。
   强制拆盘时只等锁外拷贝，不再等 ACK，未结算的事件随盘丢弃。
6. `AppKernel` 在同一批内先处理 `FilledCount` 个槽，再应用 `Closed[]`。最后一份引用释放时，
   在锁外调用 `write_event_finished`，成功提交该事件的 staging，失败回滚整笔 staging。
7. 业务宿主的提交线程把 staging 记录写进媒体（`AppKernel` 不持有媒体，也没有
   commit 线程）。

固定语义：

- 每盘按 `EventId` 维护写事件。事件表持有一份引用，每个准入分片从 `Begin` 到 `End`
  各持一份。首个本地失败阻止后续分片进入 staging。首次 `Closed` 记录最终状态、关闭准入
  并释放表引用。有分片尚未退出时保留表项，最后一方摘链并通知宿主。
- 驱动保证终态后不再交付该事件的分片，AK 只跟踪活跃事件。首次分配失败可能没有表项，
  此时失败终态无需回调。没有表项的成功终态记为协议错误。
- 写批的批级失败只表示命令未被受理；受理后逐项结果看 `FilledCount`、`Closed[]`
  和 `AckStatus`。逐项 `AckStatus` 码只用于发现协议违规（`2` 记协议失败），`0` /
  `1` 都不收口 staging；staging 只按 `Closed[].Status` 提交或回滚。
- `stage_write` 成功不代表这笔系统写已经最终成立；“写成功”表示记录已进 staging，
  不表示已落盘。
- 走暂存路径的 fragment，ack 发生在写进媒体之前；落盘由宿主自己的提交线程负责。
- `write_event_finished` 成功到来前，业务宿主必须保留该 `EventId` 的 staged write 记录。
- `write_event_finished` 成功表示该写请求的所有 seq 都已被接收/ack，同样不表示
  媒体已落盘；宿主收到后再安排写回媒体。
- 一个 `EventId` 的终态是原子的：整笔成功或整笔失败。失败时宿主丢弃该事件的整个
  staging，不保留已成功的 seq。
- 走直写路径的 fragment 在 ack 结算时已经进媒体，失败终态之后没有可回退的暂存记录。
  这条路径只管吞吐，不提供写失败回退。
- 磁盘移除/关闭不保证逐事件终态回调：记录直接释放，宿主靠 `DeviceRemoved` / close
  清理 staging。
- 安全弹出时，驱动的终态交付和 AppKernel 写 worker 的结果处理分两步等待，见 5.3。

## 8. 取消模型

`AppKernel` 不改变现有取消范围：

- 系统侧取消只追到 `SCSI`。
- `AppKernel` 不向业务宿主上浮“某个系统请求已取消”的额外协议。
- 业务宿主继续只实现可见读视图、暂存写入、暂存提交和暂存丢弃。
- `READ_BATCH` 携带的 ack 和 `WRITE_BATCH` 携带的 ack 可以晚到。
- stale / cancelled / not found 仍由 `SCSI` 在 ACK 到达时最终判定。

因此：

- `write_event_finished` 的失败终态可能对应真正失败，也可能对应取消后的晚到 ACK。
- 本地失败后，后续同 `EventId` 的分片只回失败 ack。驱动仅等待已经派发的分片，
  回调等待驱动的 `Closed` 和已准入分片退出。
- 业务宿主只能把它当作“这笔 staged write 不能再提交”，不能反推系统仍然保留原始请求。

## 9. 线程与并发规则

`AppKernel` 是用户态唯一数据面线程所有者。

固定线程模型：

- per-disk read workers（仅槽路径）。
- per-disk write workers（仅槽路径）。
- session 级 event worker：每会话一条，常驻一个 event slot，按 `DiskHandle` 路由。
- session 级 heartbeat 线程（内部固定 1 秒）。
- session 级 response 队列（固定 64）。
- session 级 session notice 队列（固定 64）。
- 页交付盘没有数据面 worker。

固定规则：

- 业务宿主不允许再包一层外部 read/write worker pool。
- `AppKernel` 内部线程只负责协议推进和调度，不持有介质锁。
- `AK_DISK_OPS` 回调可以与同盘其他回合并发，也可以与 `release_*` 并发；宿主自己保证
  介质锁、staged write 记录、overlay 读视图和 LBA overlap 策略正确。
- DIRECT 读源由携带 ACK 的 IOCTL 最终完成后归还。返回 `ERROR_IO_PENDING` 时仍持有租约。
  SCSI 消费完带直接地址的 ACK 后，即使没有新读填槽也会完成本批。
- 读租约期间介质内存不能被提交写覆盖、重映射或释放；写占用期间不能让读租约覆盖同一段。
- `disk_ctx` 必须在 `AkRemoveDisk` 或 `AkClose` 返回前一直有效。
- close owner 的 `AkClose` 成功返回、或取得拆除权的 `AkRemoveDisk` 成功返回后，不再有
  任何后台线程访问对应 `disk_ctx`；返回 `DEVICE_BUSY` 的并发 remove 不代表拆除完成。
- 业务宿主持续调用 `AkWaitResponse` 或 `AkPollResponse` 消费生命周期响应，
  通过 `on_event` 处理盘级事件，通过 `write_event_finished` 处理写终态。
- `write_event_finished` 由处理 `Closed` 或结束最后一个分片的写 worker 调用。
  同一事件的已准入分片均已退出，其他事件仍可以并发。宿主不能依赖固定的回调线程。

句柄与并发规则：

- 所有盘与会话句柄入口先查表并取得引用。并发移除在盘仍处于 `Removing` 时返回
  `DEVICE_BUSY`，已 `Closed` 或句柄已撤销时返回 `NOT_FOUND`。
- 会话 `LifecycleLock` 是生命周期门：
  - 共享：`AkCreateDisk`、`AkRemoveDisk`。
  - 独占：`AkRemoveAllDisks`、`AkClose`、会话销毁。
  - `AkNotifyDiskDataChanged` 与查询（Disk State/Stats/
    WaitState）不取该门，只靠盘 pin 与盘 entry 的会话引用保活。notify 可能在
    worker 的宿主回调同步栈上调用，取共享门会与 close 的“持独占门等 worker
    join”形成死锁。
- 句柄表锁只覆盖查找并取得引用、分配和撤销。取得引用后先放表锁，再取生命周期门。
  批量移除在独占门内发送命令。KMDF 遇到尚未完成发布或已由其他事务认领的行时，
  在认领任何行前返回忙，AppKernel 按控制命令退避重试。成功后持 `DisksLock` 固定盘快照的引用，
  放开 `DisksLock` 后逐盘拆除。
- `AkClaimTeardown` 只允许一个线程把 `Running` 或 `Broken` 改为 `Removing`（盘）
  或 `Closing`（会话）。若 `DeviceRemoved` 已在拆盘，批量移除在 `WaitLock` 下检查
  `Removing` 并等待 `TeardownDone`。拆盘方在同一把锁下置 `Closed` 并唤醒等待者，
  随后才入队 `AkResponseDiskRemoved`。
- `GateLock` 控制普通回调准入。资源归还、`write_event_finished` 和最后一次
  `DeviceRemoved` 都计入 `HostCallbacksActive`。持有 `GateLock`、`WaitLock` 或
  `WriteEventLock` 时不调用宿主。
- `ControlFile` 和 `SessionId` 在启动后台线程前确定。`TransportReady` 控制新请求准入，
  已取得的会话引用和线程退出顺序保证控制句柄有效。会话与盘的 `LastError` 独立原子读写。
- 关闭方先置 `Closing` 阻止新建盘，停止心跳，使用已持有的控制句柄发送一次 `CloseSession`（8）。
  `Broken` 仍可发这条命令。关闭结果即使是取消也不重发，最后句柄清理负责兜底。
  KMDF 唤醒在途建盘和弹出，等介质停止、端点解绑和槽归还后允许宿主退出。若无法确认
  安全解绑，仍等待子设备清理。普通 `RemoveAllDisks`（5）保留会话，成功时同步拆盘。
  两条命令均要求当前会话 ID、空载荷、盘号与标志为零。随后关闭方取独占门，等待
  事件线程退出并拆除所有盘。放开门后撤销会话句柄，置 `Closed`，关闭传输准入和队列，
  再归还自身引用。最后一次释放在 `LifecycleLock` 下置 `ReferencesDrained` 并通知关闭方，
  关闭方确认后才关闭控制句柄并释放会话。
- `AkClose`、`AkCreateDisk`、`AkRemoveAllDisks`、盘 API 之间都可以并发：迟到的
  create 在会话已 retire 时得到 `NOT_FOUND`，不会解引用失效 session。

## 10. 当前不做的事情

本方案不做：

- plugin 化。
- 多宿主 ABI 兼容承诺。
- “AppKernel C + AppKernel C++ 双实现”。
- 业务宿主直通底层 `IOCTL` 的旁路接口。
- 旁路绕过 staging/finalize 语义直接改介质。
- 只收掉本地 runtime、不通知驱动的公开路径。

## 11. 实现要求

当前阶段按以下顺序保持：

1. 保持 `AppKernel` 作为唯一用户态数据面内核，不把协议运行时重新散回宿主。
2. 保持介质、暂存层、overlay 读视图和介质锁只归业务宿主所有。
3. 继续让主宿主和辅助宿主都通过 `AppKernel` 接入，不再新增旁路实现。
4. 同步维护 `AppKernel SDK` 文档，收敛导出接口、调用时序、宿主职责和错误语义。

完成后的最终形态必须是：

- 业务宿主只拥有控制和介质。
- `AppKernel` 只拥有协议和运行时。
- 驱动只拥有 session、target queue 和系统 I/O。
- DLL 导出接口在 `MSVC` / `MinGW` 下都可构建、可链接、可被宿主调用。
- `SDK` 文档能够单独指导宿主完成接入，而不需要回头翻实现源码猜接口语义。
