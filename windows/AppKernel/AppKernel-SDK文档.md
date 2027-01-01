# AppKernel SDK文档

本文档面向 `AppKernel` 的宿主接入方，描述当前唯一有效的 `DLL + C ABI` 使用方式。

如果你在看的是：

- 业务宿主如何接入 `AppKernel`
- 业务宿主需要实现哪些回调
- 读直通、写暂存、写直写如何走通
- `AkOpen / AkCreateDisk / AkWaitResponse / AkClose` 应该怎么用

看这份文档即可。

如果你需要的是：

- 为什么系统整体要拆成 `业务宿主 -> AppKernel -> KMDF -> SCSI`
- 各层职责为什么这样划
- 未来结构为什么不能回到旧模型

请看 [AppKernel设计文档](./AppKernel设计文档.md)。

## 目录

1. [目标与范围](#1-目标与范围)
2. [交付物](#2-交付物)
3. [当前版本规则](#3-当前版本规则)
4. [快速接入路径](#4-快速接入路径)
5. [对外接口总览](#5-对外接口总览)
6. [Session API](#6-session-api)
7. [Disk API](#7-disk-api)
8. [宿主必须实现的 AK_DISK_OPS](#8-宿主必须实现的-ak_disk_ops)
9. [事件模型](#9-事件模型)
10. [写路径语义](#10-写路径语义)
11. [推荐宿主线程模型](#11-推荐宿主线程模型)
12. [常用状态码](#12-常用状态码)
13. [最小接入示例](#13-最小接入示例)
14. [宿主接入检查清单](#14-宿主接入检查清单)

`AppKernel` 属于 App-owned 一侧：应用持有 `Media`/访问资源与盘对象，通过 `BackendRust` 或自有宿主实现 `AK_DISK_OPS`。`AppKernel` 不消费 ByteIO 描述符；`BackendRust` 在槽路径消费 ByteIO 四操作（`read_at`/`write_at`/`fill_range`/`flush`）并转换为回调，在页路径消费 `DiskAccess::Page(Section)`。两条架构和 ByteIO 接线见 [架构总览](../../docs/overview/architecture.md) 与 [ByteIO 绑定与组件接入](../../docs/public/byteio-sdk.md)。

## 1. 目标与范围

`AppKernel` 是纯 `C` 的用户态数据面内核，以 `Windows DLL` 形式交付。

它只负责：

- `KMDF` 控制会话打开、内部 heartbeat（固定 1 秒）、关闭。
- 槽路径按盘维护 read worker、write worker；页交付盘不启动数据面 worker。
- 每个会话一个 event worker，同步调用宿主的 `on_event`；建盘 `Starting` 窗口缓存的事件由 `AkCreateDisk` 线程在 `DiskOnline` 之后交付。
- 投递 `READ_BATCH` 与 `WRITE_BATCH`，一条命令同时带上一批的 ack 和本批的槽。
- 写 ack 只随 `WRITE_BATCH` 的请求体携带；零槽（`SlotCount == 0`）的
  `WRITE_BATCH` 用来冲刷未满写批。
- 常驻投递会话级 `POST_EVENT_SLOT`，接驱动主动上报的盘级事件。
- 把写路径确定为“宿主给得出媒体地址就直写，给不出就 `stage_write` 暂存”。
- 通过 session 级 response / notice 队列把最终状态回传给宿主。

它不负责：

- 驱动安装、卸载、修复。
- 系统设备路径枚举。
- 介质、暂存层、overlay 读视图。
- 系统取消的全链路上浮。
- CLI、压测、业务逻辑。

当前分层固定为：

1. 业务宿主
2. `AppKernel`
3. `YumeDiskKMDF`
4. `YumeDiskSCSI`

补充固定约束：

- `AppKernel` 不承接系统可见盘枚举。
- 当前宿主链路不枚举系统设备路径，建盘成功以盘句柄/runtime/lifecycle/online 为准。

## 2. 交付物

`AppKernel SDK` 的交付范围固定为：

- `AppKernel.dll`
- 对应 import library
- 公开头文件 [include/appkernel.h](./include/appkernel.h)
- 本文档

公开 ABI 约束固定为：

- 纯 `C ABI`
- 句柄类型：`AK_SESSION_HANDLE`、`AK_DISK_HANDLE`（都是 `UINT32`）
- **两个句柄都是实现内部的 32 位 id，不是指针**。`0` 永远无效。宿主只能
  原样保存和传回：不得解引用、做指针算术，也不得按大小/奇偶等数值特征做业务
  判断。句柄失效后继续传入对应 API 会返回 `AK_STATUS_NOT_FOUND`，不会
  访问已释放内存。`0` 句柄返回 `AK_STATUS_INVALID_PARAMETER`。
- 两类句柄各自维护句柄表：把盘句柄误传给 session API（或反之）返回
  `AK_STATUS_NOT_FOUND`。
- 句柄值由“bit31 类型位 + 16 位代际 + 15 位索引”组成：索引会复用，索引 0 保留，
  两类句柄可用槽分别为 63 和 1023；代际在每次 retire 时递增，到 `0xFFFF` 后再 retire
  就烧掉该槽而不是回绕，因此旧句柄不会 ABA 到新对象。句柄表容量不是驱动可接纳的盘数：
  KMDF 单会话最多 `16` 个盘行，超出时建盘返回驱动侧资源错误。
- 会话句柄持有自己的引用计数；每个盘 entry 在存活期间也持有一份会话引用，
  因此只要还有盘句柄或盘查询 pin，会话对象就不会被释放。
- 当前只支持 x64。
- 公开结构只使用 `POD + Win32 基础类型`
- 调用约定固定为 `AK_CALL`，当前值为 `__cdecl`
- 宿主侧不要定义 `AK_BUILD_DLL`

当前要求同时兼容：

- `MSVC`
- `MinGW`

仓内现有的宿主实现按语言分布：

| 宿主 | 位置 | 说明 |
| --- | --- | --- |
| `BackendRust` | `windows/BackendRust/src/runtime/` | Rust 宿主，`callbacks.rs` 实现全部 `AK_DISK_OPS` |
| `rust-cli` | `windows/rust-cli/src/cli/host/` | 通过 `BackendRust` 接入的最小宿主 |
| `tauri-client` | `windows/tauri-client/src-tauri/` | 通过 `BackendRust` 接入的桌面客户端 |

这三个宿主都使用 Rust FFI 声明（`windows/BackendRust/src/appkernel.rs`）。C/C++ 宿主可直接包含 `include/appkernel.h`。

## 3. 当前版本规则

版本规则已经确定为唯一约定，不再单独维护“协议版本”。

- 版本格式：`A.B.C.D`
- 每段范围：`0-255`
- 底层表示：大端序 `UINT32`
- 当前版本：`0.1.2.3`
- 当前常量：`AK_VERSION_BE == 0x00010203`

`AK_VERSION_BE` 不是独立常量，它等于 `windows/shared/yumedisk_proto.h` 里的
`YUMEDISK_COMPONENT_VERSION_BE`。`AppKernel`、`YumeDiskKMDF`、`YumeDiskSCSI`
三个组件共用这一个版本值，改版本只改这一处。

`AkOpen` 会在打开时对 `KMDF` 做硬校验：

1. 查询 `KMDF` 版本。
2. 检查 `KMDF == YUMEDISK_COMPONENT_VERSION_BE`。

上述任意一步失败，`AkOpen` 就直接失败，不允许降级继续跑。版本不一致时日志里会同时打印期望值和实际值。

`SCSI` 是 `KMDF` 建出来的子设备，没有子设备时版本未知，因此没有独立的版本查询，也不在
`AkOpen` 阶段校验。`YumeDiskSCSI` 起步后把自己的版本上报给 `KMDF`；每次 `AkCreateDisk`
都由 `KMDF` 校验，不匹配时建盘失败，`AkCreateDisk` 返回 `STATUS_REVISION_MISMATCH`
（`0xC0000059`）；`BackendRust` 把该状态映射成错误文本 `scsi-version-mismatch`。

本次“句柄表 + retire”改变了 `AkRemoveDisk` / 查询 / Notify 的失效行为
（从调用方约定“不得再用旧句柄”变为运行时返回 `NOT_FOUND` / `DEVICE_BUSY`），
属于行为契约变化。版本值由发布决定统一修改
`windows/shared/yumedisk_proto.h` 的 `YUMEDISK_COMPONENT_VERSION_BE`；本轮按
“`AK_VERSION_BE` 暂不动”的约束继续沿用既有版本值，不在实现中单独 bump。

固定规则：

- 运行时兼容性只看 `VersionBe`。
- 不再额外查询或判定 `SCSI Features`。
- 不再维护第二套 `ProtocolVersion` / capability gate。

如果宿主需要在打开 session 之前单独看 `AppKernel` 与 `KMDF` 的版本（例如安装程序核对、关于页），调用
`AkQueryComponentVersions`。它不需要会话句柄，自己打开一次控制设备，查完即关。

注意：

- `AK_SESSION_STATE` 与 `AK_COMPONENT_VERSIONS` 里的版本字段都是原始 `UINT32`；`KmdfMaxDisks` 是 KMDF 返回的单会话最大盘数。
- `AppKernel` 不负责把它们转成点分十进制字符串。
- 版本格式化属于业务宿主展示层职责。

## 4. 快速接入路径

宿主的最小接入顺序固定为：

1. 准备日志函数 `AK_LOG_FN`。
2. 调用 `AkOpen` 打开 session。
3. 启动一个专门的 response 消费线程，持续 `AkWaitResponse` 或 `AkPollResponse`。
4. 启动一个专门的 session notice 消费线程，持续 `AkWaitSessionNotice` 或 `AkPollSessionNotice`。
5. 为每个盘准备自己的 `disk_ctx` 和 `AK_DISK_OPS`。
6. 调用 `AkCreateDisk` 建盘。
7. 收到 `AkResponseDiskOnline` 后，按 `ClientToken` / `DiskHandle` 更新该盘的 runtime 状态。
8. 在 `write_event_finished` 里按 `Status` 提交或丢弃该 `EventId` 的 staging。
9. 收到 `AkSessionNoticeBroken` 后，停止新流程并进入关闭/重建。
10. 退出时先 `AkRemoveDisk`，最后 `AkClose`。

不要把事件消费做成“有空再看”的附属逻辑。对写路径来说，最终事件是决定这笔写结果的一环。

`AK_DISK_OPS` 的最小可用实现是 `read_bytes` + `stage_write` + `on_event` 加一对写槽缓冲回调。
`read_source` / `release_read_sources` 与 `write_target` / `release_write_targets` 是可选的性能路径：
不提供时读写全部走拷贝，功能不受影响。见第 8 节。

## 5. 对外接口总览

公开头文件见 [include/appkernel.h](./include/appkernel.h)。

当前导出函数只有这几组：

- session 生命周期
  - `AkOpen`
  - `AkClose`
  - `AkRemoveAllDisks`
- session 观测
  - `AkQuerySessionState`
  - `AkQuerySessionStats`
  - `AkQueryComponentVersions`
  - `AkWaitResponse`
  - `AkPollResponse`
  - `AkWaitSessionNotice`
  - `AkPollSessionNotice`
- disk 生命周期
  - `AkCreateDisk`
  - `AkRemoveDisk`
  - `AkNotifyDiskDataChanged`
- disk 观测
  - `AkQueryDiskState`
  - `AkQueryDiskStats`
  - `AkQueryDiskWaitState`

如果后续代码与本文档出现冲突，以 [include/appkernel.h](./include/appkernel.h) 为准；如果头文件变化，本文档也必须同步更新。

## 6. Session API

### 6.1 `AkOpen`

函数：

```c
AK_STATUS AK_CALL AkOpen(
    const AK_OPEN_PARAMS* params,
    AK_SESSION_HANDLE* out_session);
```

输入：

日志回调签名：

```c
typedef VOID(AK_CALL* AK_LOG_FN)(
    void* log_ctx,
    INT level,
    const char* text);
```

结构：

```c
typedef struct AK_OPEN_PARAMS {
    UINT32 InitialResponseQueueCapacity;
    UINT32 InitialSessionNoticeQueueCapacity;
    AK_LOG_FN LogFn;
    void* LogCtx;
} AK_OPEN_PARAMS;
```

约束：

- `params` 不能为空。
- `out_session` 不能为空。
- 成功时 `*out_session` 是新的 `UINT32` 会话句柄（纯 id，不是可解引用指针）；
  失败时置 `0`。`0` 永远不是有效句柄。
- `InitialResponseQueueCapacity` 必须大于 `0`。
- `InitialSessionNoticeQueueCapacity` 必须大于 `0`。
- `LogFn` 可以为空。
- 如果提供 `LogFn`，它必须是线程安全且尽量短路径的；`AppKernel` 可能从调用线程、heartbeat 线程和 disk worker 线程并发调用它。

字段含义：

| 字段 | 含义 | 备注 |
| --- | --- | --- |
| `InitialResponseQueueCapacity` | 保留参数 | 必须大于 `0`；当前实现固定 64 条，不再扩容 |
| `InitialSessionNoticeQueueCapacity` | 保留参数 | 必须大于 `0`；当前实现固定 64 条，不再扩容 |
| `LogFn` | 可选日志回调 | 为 `NULL` 时表示宿主不接收 `AppKernel` 日志 |
| `LogCtx` | 原样回传给 `LogFn` 的宿主私有上下文指针 | 常见做法是传宿主 logger、运行时上下文或 `this` 指针 |

`AK_LOG_FN` 参数含义：

| 参数 | 含义 | 备注 |
| --- | --- | --- |
| `log_ctx` | 就是 `AK_OPEN_PARAMS.LogCtx` | 宿主透传上下文 |
| `level` | 日志级别整数值 | 当前实现主要使用 `1=信息`、`3=错误`，其他值暂时按保留处理 |
| `text` | 日志文本 | 窄字符串；只保证本次回调期间可读，宿主若需长期持有应自行复制 |

成功后保证：

- 控制设备已打开。
- `KMDF` 版本已完成校验。
- 内部 heartbeat（固定 1 秒）已发送成功。
- 会话事件线程已成功投递首个事件槽，heartbeat 线程已经启动。
- session 已进入 `AkStateRunning`。

控制接口只解析一次，最多打开一次。接口缺失或打开失败时，`*out_session` 为零；
返回值遵循 AK 状态约定，立即调用 `GetLastError()` 可读取原始 Win32 错误。
`AkQueryComponentVersions` 也不等待设备出现。

常见失败含义：

- `AK_STATUS_DEVICE_BUSY`：设备初始化或旧会话仍在关闭，输出句柄为零。本次会话打开失败，
  由宿主提示用户。AK 不自动等待重开。
- `AK_STATUS_SHARING_VIOLATION`：另一打开者已预约或持有会话。
- `AK_STATUS_NOT_FOUND`
  - 控制设备不存在，通常表示驱动未安装或 devnode 未创建成功。
- `AK_STATUS_NOT_SUPPORTED`
  - 协议或能力路径当前不可用。
  - `AkOpen` 阶段最常见含义是 `KMDF` 版本与 `AK_VERSION_BE` 不一致；`SCSI` 版本由每次建盘单独校验。
- `AK_STATUS_INSUFFICIENT_RESOURCES`
  - 本地对象、事件队列或线程资源不足。
- 其他错误
  - 可通过日志和 `NTSTATUS` 十六进制值继续排查。

### 6.2 `AkClose`

函数：

```c
VOID AK_CALL AkClose(
    AK_SESSION_HANDLE session);
```

语义：

- 同步关闭（close owner），且是全有或全无：owner 返回即表示所有盘 worker 已退出；
  有一个盘停不下来就不返回。
- 先阻止新建盘、停止心跳，发送一次独立的 `CloseSession`。KMDF 唤醒在途建盘及弹出等待，排空宿主资源。
  随后 AK 取得会话生命周期独占锁，等待事件线程退出，逐盘释放本地资源并撤销句柄。
  关闭期间，尚未发布的建盘可能返回 `AK_STATUS_DELETE_PENDING`，未取得会话的调用返回 `AK_STATUS_NOT_FOUND`。
- 已确认介质停用、端点解绑后，子设备的 PnP 清理可以晚于关闭返回。无法确认时仍同步等待。
  进程退出的最后句柄清理由 KMDF 工作项收尾。在 `Closing` 期间，新的 `AkOpen` 立即返回
  `AK_STATUS_DEVICE_BUSY`。是否重试由宿主决定，AK 不设置固定等待时间。
- 退出 D0 时暂停新会话和建盘，未发布的建盘回滚。系统睡眠或休眠保留已受理的弹出裁决，
  恢复后只使用原截止时间内剩余的清醒时间。关闭、移除或原 SCSI 请求失效仍可中止弹出。
  恢复后可继续使用仍活跃的会话及盘句柄。关闭中的会话不会恢复。
- sweep 完成后，会话内所有盘句柄都已失效；此后用旧句柄调用任何盘 API 返回
  `AK_STATUS_NOT_FOUND`。会话句柄本身在 sweep 完成、独占门释放后 retire；之后用旧句柄
  调用 session API 返回 `AK_STATUS_NOT_FOUND`（`AkClose` 幂等返回）。对象内存由最后一个
  内部 pin / 盘 entry 引用归还后回收。
- 进程退出路径不要调用 `AkClose`：退出应按 Discard 直接结束，由进程终止回收；`AkClose` 只用于显式关闭会话。

宿主侧固定要求：

- close owner 的 `AkClose` 返回前，所有 `disk_ctx`、介质对象、暂存记录都必须继续有效。
- close owner 的 `AkClose` 返回后，宿主才可以安全释放这些资源。非 owner 的提前返回
  只说明它没有抢到关闭权，不代表盘 worker 已经退出。
- `AkClose` 与 `AkCreateDisk`、`AkRemoveDisk`、Notify / 查询可以并发：所有入口
  先 lookup+pin 各自句柄；`AkClose` 会等已进入的调用归还 pin、并且等所有盘 entry
  归还 session 引用后再释放。迟到的 create 在会话已 retire 时返回
  `AK_STATUS_NOT_FOUND`，不会解引用失效 session。
- 并发 `AkClose` 以第一个进入者为 close owner；其他调用者可能在实际销毁完成前返回。
  宿主仍应只安排一个 close owner。`AK_OPEN_PARAMS.LogCtx` / `LogFn` 必须存活到
  close owner 的 `AkClose` 返回；非 owner 提前返回不能作为释放日志上下文的信号。
- 关闭前仍推荐先完成所有单盘删除；`AkClose` 的 sweep 是兜底，不是正常的单盘拆除接口。

### 6.3 `AkRemoveAllDisks`

函数：

```c
AK_STATUS AK_CALL AkRemoveAllDisks(
    AK_SESSION_HANDLE session);
```

当前语义要特别注意：

- 它是一个“向驱动发送 `REMOVE_ALL`”的 session 级控制命令。
- 它不是宿主本地 disk runtime 的主生命周期接口；正常单盘删除仍用 `AkRemoveDisk`。
- `REMOVE_ALL` 成功后，它会同步清理会话内所有盘的本地 runtime（worker、`disk_ctx`
  契约、句柄），行为与逐盘 teardown 一致，只是不再逐盘下发 `REMOVE_DISK`。
- 它取会话生命周期门：与 `AkCreateDisk` / `AkRemoveDisk` 线性化，
  `AkClose` 不会与它交错。Notify 不取这把门，只靠盘 pin 与盘 entry 的
  会话引用保活；它们可能在这次 sweep 中拿到 `DEVICE_NOT_READY` 或 `NOT_FOUND`。
- 会话不在 `AkStateRunning` 时直接返回 `AK_STATUS_NOT_FOUND`，不下发 `REMOVE_ALL`，
  也不碰任何盘。
- 驱动侧确认 `REMOVE_ALL` 成功后，AppKernel 会对会话内所有盘执行同一套 teardown
  （不再逐盘下发 `REMOVE_DISK`），然后 retire 它们：返回后这些盘句柄
  全部失效，再用旧句柄调用盘 API 返回 `AK_STATUS_NOT_FOUND`。
- 被挡住的新 `AkCreateDisk` 在 `AkRemoveAllDisks` 返回后可以继续建盘（会话仍然
  Running）；被挡住的单盘 remove 在拿到共享门后会看到句柄已 retired，返回
  `AK_STATUS_NOT_FOUND`。

推荐用法：

- 作为会话级紧急控制命令使用。
- 正常删盘仍然优先逐盘 `AkRemoveDisk`。
- 最终退出仍然优先 `AkClose` 收尾。

### 6.4 `AkQuerySessionState` / `AkQuerySessionStats`

函数：

```c
AK_STATUS AK_CALL AkQuerySessionState(
    AK_SESSION_HANDLE session,
    AK_SESSION_STATE* out_state);

AK_STATUS AK_CALL AkQuerySessionStats(
    AK_SESSION_HANDLE session,
    AK_SESSION_STATS* out_stats);
```

`state` 和 `stats` 是两类不同信息：

- `state` 只回答“现在是什么状态”
- `stats` 只回答“累计发生过多少次”

`AK_LIFECYCLE_STATE` 枚举值：

| 枚举值 | 数值 | 含义 | 典型出现位置 |
| --- | --- | --- | --- |
| `AkStateInit` | `0` | 对象刚创建，还没开始启动 | session/disk 初建后 |
| `AkStateStarting` | `1` | 正在打开 session 或正在建盘 | `AkOpen`、`AkCreateDisk` 过程中 |
| `AkStateRunning` | `2` | 当前对象处于正常运行态 | 稳态运行期间 |
| `AkStateRemoving` | `3` | 盘对象正在删盘收尾 | `AkRemoveDisk` 过程中 |
| `AkStateClosing` | `4` | session 正在关闭收尾 | `AkClose` 过程中 |
| `AkStateClosed` | `5` | 对象已经关闭完成 | close/remove 收尾后 |
| `AkStateBroken` | `6` | 运行时已经损坏，不能再继续信任 | heartbeat/transport/协议失效后 |

`AK_SESSION_STATE`：

```c
typedef struct AK_SESSION_STATE {
    AK_LIFECYCLE_STATE Lifecycle;
    UINT64 SessionId;
    BOOLEAN HeartbeatRunning;
    BOOLEAN TransportReady;
    UINT32 DiskCount;
    UINT32 AppKernelVersionBe;
    UINT32 KmdfVersionBe;
    UINT32 KmdfMaxDisks;
    AK_STATUS LastError;
} AK_SESSION_STATE;
```

字段含义：

| 字段 | 含义 | 备注 |
| --- | --- | --- |
| `Lifecycle` | 当前 session 生命周期 | 取值见上面的 `AK_LIFECYCLE_STATE` |
| `SessionId` | 驱动侧 session 标识 | 宿主通常只用于观测和日志 |
| `HeartbeatRunning` | heartbeat 线程是否仍在运行 | `TRUE` 不代表盘一定健康，只表示线程仍在跑 |
| `TransportReady` | 当前控制通道是否仍可用 | 变成 `FALSE` 后当前 session 不再可信 |
| `DiskCount` | 当前 `AppKernel` 已注册的盘数 | 是 runtime 内已注册盘数，不是系统可见盘数 |
| `AppKernelVersionBe` | `AppKernel` 自身版本号，原始大端序 `UINT32` | 需要宿主自己格式化成点分十进制 |
| `KmdfVersionBe` | 当前已连接 `KMDF` 组件版本号，原始大端序 `UINT32` | `AkOpen` 成功后应与 `AppKernelVersionBe` 相等 |
| `KmdfMaxDisks` | `AkOpen` 查询 `KMDF` 后缓存的最大盘数 | 来自 `YUMEDISK_KMDF_INFO.MaxDisks` |
| `LastError` | 最近一次会话级错误状态 | 常用于 `Broken` 后排查 |

`AK_SESSION_STATS`：

```c
typedef struct AK_SESSION_STATS {
    UINT64 HeartbeatSent;
    UINT64 CommandFailures;
    UINT64 ProtocolFailures;
    UINT64 ResponsesQueued;
    UINT64 ResponsesDropped;
    UINT64 SessionNoticesQueued;
    UINT64 SessionNoticesDropped;
} AK_SESSION_STATS;
```

字段含义：

| 字段 | 含义 | 备注 |
| --- | --- | --- |
| `HeartbeatSent` | 已成功发送的 heartbeat 次数 | 包含 `AkOpen` 内的首次 heartbeat |
| `CommandFailures` | 运行命令失败累计次数 | 包含控制命令、批投递、ACK 发送、wait/cancel 等失败 |
| `ProtocolFailures` | 协议层约束失败累计次数 | 例如批结果格式校验失败、ack 被驱动拒绝、事件长度不足、协议不支持 |
| `ResponsesQueued` | 已成功压入 session response 队列的总数 | 不是已消费 response 数 |
| `ResponsesDropped` | 无法保留的 response 总数 | 队列满时累计；随后会话置 `Broken`、清 `TransportReady` |
| `SessionNoticesQueued` | 已成功压入 session notice 队列的总数 | 当前最小流程主要是 `Broken` |
| `SessionNoticesDropped` | 无法保留的 session notice 总数 | 队列满时累计；会话置 `Broken` |

失效语义：两个查询入口都先 lookup+pin 会话句柄。`0` 返回
`AK_STATUS_INVALID_PARAMETER`；会话已 close 并 retire 时返回
`AK_STATUS_NOT_FOUND`。close 进行中时仍可读到 `Closing` 快照；已经 pin 住的查询也可能
读到 `Closed`；retire 之后的新调用返回 `AK_STATUS_NOT_FOUND`。

### 6.5 `AkQueryComponentVersions`

函数：

```c
AK_STATUS AK_CALL AkQueryComponentVersions(
    AK_COMPONENT_VERSIONS* out_versions);

typedef struct AK_COMPONENT_VERSIONS {
    UINT32 AppKernelVersionBe;
    UINT32 KmdfVersionBe;
    UINT32 KmdfMaxDisks;
} AK_COMPONENT_VERSIONS;
```

语义：

- 与 session 无关，不需要会话句柄。
- 内部自己打开一次控制设备查询 `KMDF`，查完关闭；`SCSI` 版本不在这里查询。
- `AppKernelVersionBe` 直接取本 DLL 的 `AK_VERSION_BE`，与驱动是否在位无关。
- `KmdfVersionBe` 在查询失败时保持 `0`。
- `KmdfMaxDisks` 取 `QueryKmdfInfo` 响应里的 `MaxDisks`，在查询失败时保持 `0`。

返回值：

- 全部查询成功返回 `AK_STATUS_SUCCESS`。
- 控制设备打不开时返回打开失败的状态，只有 `AppKernelVersionBe` 有效，`KmdfVersionBe` 与 `KmdfMaxDisks` 保持 `0`。
- `KMDF` 查询失败时返回该失败状态，`KmdfVersionBe` 与 `KmdfMaxDisks` 保持 `0`。

`BackendRust` 封装为 `BackendContext::query_component_version_snapshot()`：session 已打开时直接读
`AK_SESSION_STATE`，否则调用 `AkQueryComponentVersions`。输出两个已格式化的 `a.b.c.d` 文本
（`AppKernel` 与驱动/KMDF）和 `max_disk_count`；查不到的版本（值为 `0`）输出空串，查询失败时
`max_disk_count` 为 `0`。

### 6.6 `AkWaitResponse` / `AkPollResponse`

函数：

```c
AK_STATUS AK_CALL AkWaitResponse(
    AK_SESSION_HANDLE session,
    DWORD timeout_ms,
    AK_RESPONSE* out_response);

AK_STATUS AK_CALL AkPollResponse(
    AK_SESSION_HANDLE session,
    AK_RESPONSE* out_response);
```

行为：

- `AkWaitResponse`
  - 阻塞等待一个 response。
  - 超时返回 `AK_STATUS_TIMEOUT`。
- `AkPollResponse`
  - 非阻塞。
  - 没有 response 时返回 `AK_STATUS_NO_MORE_ENTRIES`。

固定规则：

- response 队列是 session-owned FIFO。
- `AppKernel` 不会帮宿主二次分发 response。
- 最好只让一个宿主线程直接消费 `AkWaitResponse / AkPollResponse`。
- 如果宿主需要 fan-out，请在宿主层自行转发。
- 入口先 lookup+pin 会话句柄；会话已 close/retire 时返回
  `AK_STATUS_NOT_FOUND`，消费线程应据此退出。`AkClose` 会 SetEvent 唤醒正在
  等待的消费线程，并在它们归还 pin 后才销毁队列。

### 6.7 `AkWaitSessionNotice` / `AkPollSessionNotice`

函数：

```c
AK_STATUS AK_CALL AkWaitSessionNotice(
    AK_SESSION_HANDLE session,
    DWORD timeout_ms,
    AK_SESSION_NOTICE* out_notice);

AK_STATUS AK_CALL AkPollSessionNotice(
    AK_SESSION_HANDLE session,
    AK_SESSION_NOTICE* out_notice);
```

行为：

- `AkWaitSessionNotice`
  - 阻塞等待一个 session notice。
  - 超时返回 `AK_STATUS_TIMEOUT`。
- `AkPollSessionNotice`
  - 非阻塞。
  - 没有 notice 时返回 `AK_STATUS_NO_MORE_ENTRIES`。

固定规则：

- session notice 队列与 response 队列分开维护、分开消费。
- 当前最小流程只有 `AkSessionNoticeBroken`。
- `AkSessionNoticeBroken` 只保证“当前 session 已失效”，不保证每笔未决写都会补齐最终 response。
- 入口先 lookup+pin 会话句柄；会话已 close/retire 时返回
  `AK_STATUS_NOT_FOUND`。

## 7. Disk API

### 7.1 `AkCreateDisk`

函数：

```c
AK_STATUS AK_CALL AkCreateDisk(
    AK_SESSION_HANDLE session,
    const AK_DISK_PARAMS* params,
    const AK_DISK_OPS* disk_ops,
    void* disk_ctx,
    AK_DISK_HANDLE* out_disk);
```

参数：

```c
typedef struct AK_DISK_PARAMS {
    /* 应用侧关联 token：只在 AppKernel 的应答/诊断里原样带回，不进入驱动
       线协议。盘的真实标识是 AkCreateDisk 返回的 AK_DISK_HANDLE。 */
    UINT32 ClientToken;
    UINT32 SectorSize;
    UINT64 DiskSizeBytes;
    UINT32 QueueDepth;
    UINT32 WriteSlotBytes;
    UINT16 ReadWorkerCount;
    UINT16 WriteWorkerCount;
    UINT32 AckBatchMaxRanges;
    UINT32 ReadOnly;
    UINT32 PageDelivery;
    UINT64 MediaSection;
    WCHAR FriendlyName[YUMEDISK_FRIENDLY_NAME_MAX_CHARS];
} AK_DISK_PARAMS;
```

参数约束：

- `ClientToken` 任意值；AppKernel 不解释它，只在应答里带回
- `SectorSize > 0`
- `DiskSizeBytes > 0`
- `DiskSizeBytes % SectorSize == 0`，由 KMDF 校验
- `PageDelivery` 只能是 `0` 或 `1`
- 槽路径：`QueueDepth > 0`
- 槽路径的 `WriteSlotBytes` 至少为一个扇区，且与 64 KiB 小槽都必须是扇区的整数倍，由 KMDF 校验
- 槽路径：`AckBatchMaxRanges > 0`
- 槽路径：`ReadWorkerCount`、`WriteWorkerCount` 都在 `1..256` 之间
- 槽路径：`QueueDepth` 在 `1..16384` 之间（`64 × 256`，与下面的批量上限一起推导）
- 槽路径：`(QueueDepth + WriteWorkerCount - 1) / WriteWorkerCount <= 64`，用 64 位中间值计算，不回绕
- `ReadOnly == 0` 表示读写盘，`ReadOnly != 0` 表示只读盘
- `FriendlyName` 最多使用 `YUMEDISK_FRIENDLY_NAME_MAX_CHARS - 1` 个 UTF-16 code unit，末尾必须保留 `NUL`
- 模式校验只看“所选模式有没有给齐东西”：

  | 模式 | 必须 | 忽略/可选 |
  | --- | --- | --- |
  | `PageDelivery=1` | `MediaSection != 0`、`on_event` | 读写 worker 数和槽路径的读写回调、槽缓冲回调都被忽略 |
  | `PageDelivery=0` | `read_bytes`、`stage_write`、`on_event`；`ReadWorkerCount`、`WriteWorkerCount` 都在 `1..256` | `MediaSection` 给了也忽略；`read_source`/`write_target` 各自成对，给了必须配对 |

- `PageDelivery=1` 但 `MediaSection=0`，或 `PageDelivery=0` 但读/写回调缺失，返回 `AK_STATUS_INVALID_PARAMETER`
- `disk_ops->write_target` 与 `disk_ops->release_write_targets` 必须同时提供或同时为空
- `disk_ops->read_source` 与 `disk_ops->release_read_sources` 必须同时提供或同时为空

上面的约束在 `AkCreateDisk` 入口一次判定，任一不满足返回 `AK_STATUS_INVALID_PARAMETER`。
`AckBatchMaxRanges` 的上限由驱动侧决定，见下面字段表。

句柄语义与失败收口：

- 成功时 `*out_disk` 是新的 `UINT32` 盘句柄；它的值不是指针，宿主只能保存/传回。
- `AkCreateDisk` 在会话生命周期门的共享侧完成“分配句柄 + 注册会话盘链表 +
  启动 worker（仅槽路径）+ `CREATE_DISK` + 发布 `*out_disk`”。会话 sweep / `AkClose`
  会等它完整结束，因此不会观察到半初始化的盘。
- 建盘失败时 `*out_disk = 0`，内部会先停 worker、retire 句柄表项，再释放对象资源；
  不会留下“表里有 entry、对象已释放”的状态，也不会留下可 lookup 的句柄。
- 失败返回的 `AK_STATUS` 可能是参数错误、`DEVICE_NOT_READY`（会话未 Running）、
  `INSUFFICIENT_RESOURCES`（句柄表或 worker 资源不足），或驱动侧原样返回的
  `ALREADY_EXISTS` / `DELETE_PENDING` / 版本与协议错误。

字段解释：

| 字段 | 含义 | 备注 |
| --- | --- | --- |
| `ClientToken` | 应用侧关联 token | 不进入线协议；AppKernel 在应答/诊断里原样带回 |
| `SectorSize` | 对系统暴露的逻辑扇区大小，单位字节 | 例如 `512`、`4096` |
| `DiskSizeBytes` | 虚拟盘总容量，单位字节 | 必须按 `SectorSize` 对齐 |
| `QueueDepth` | 该盘独占的队列深度 | 不与其他盘共享 |
| `WriteSlotBytes` | 大槽批的单槽数据载荷上限 | 大槽批容量 = 槽头 + 该值；读缓冲区起步步长是扇区大小，按事件实际长度增长 |
| `ReadWorkerCount` | 读 worker 数量 | 槽路径必须 > 0；只用于分摊该盘 `QueueDepth`，不是拿来硬堆 QD |
| `WriteWorkerCount` | 写 worker 数量 | 槽路径必须 > 0；只用于分摊该盘 `QueueDepth`，不是拿来硬堆 QD |
| `AckBatchMaxRanges` | 保留的建盘参数 | `AppKernel` 只要求非 `0`；写 ack 已并入 `WRITE_BATCH`，驱动每批最多接受 `YUMEDISK_WRITE_BATCH_MAX_ACKS`（`64`）个 range |
| `ReadOnly` | 是否对系统暴露为只读盘 | `0 = 读写盘`，非 `0 = 只读盘` |
| `PageDelivery` | 是否走页交付 | `1` = 驱动直接用 `MediaSection` 服务 I/O，AppKernel 不投批、无数据面回调；`0` = 槽路径 |
| `MediaSection` | 介质页所在的 section 句柄 | 仅 `PageDelivery=1` 时有意义且必须非 `0`；`KMDF` 在应用线程上下文解析、微端口映射同一批页 |
| `FriendlyName` | Windows 设备管理器/任务管理器使用的友好名称 | 展示元数据，最多 127 个 UTF-16 code unit；设置失败不影响建盘 |

`QueueDepth` 与 `WriteWorkerCount` 的约束来自 `WaitForMultipleObjects`：写 worker 每次要等自己
那一组全部写槽事件，一次最多等 `MAXIMUM_WAIT_OBJECTS`（`64`）个句柄，所以
`ceil(QueueDepth / WriteWorkerCount)` 不能超过 64。读 worker 每批只等一个事件，不受这条约束。

`MediaSection` 的契约：

- 只有能把自己的页交给微端口的介质才需要填，典型是可写 RAW 文件映射和页交付稠密内存盘。当前客户端由应用层 `Media::section_handle()`给出非零句柄，`BackendRust::DiskAccess::Page` 把它连同容量交给 `AkCreateDisk`；ByteIO 槽路径与 `MediaSection` 互斥，不能同时交给驱动。
- 句柄值取 `Media::section_handle()`；`PageDelivery=1` 时必须非 `0`，否则建盘失败。
- `DiskSizeBytes` 不能超过 section 的实际大小，映射失败或大小不足会让建盘失败。
- 页映射或锁页失败会让本次建盘失败；不会自动降级到槽路径（页交付盘没有数据面 worker）。
- 使用期间 section 的生命周期必须覆盖整块盘，`AkRemoveDisk` 返回前不能关闭；系统弹出成功后的映射刷写与文件同步由 `DiskCallbacks::flush_page` 确认，失败保留盘与记录。
- 页交付生效后，该盘的读写在微端口内部完成，不经过宿主回调，宿主侧该盘的 I/O 统计和 `cache_busy` 会接近 0。
- `AppKernel` 不直接持有或解释 ByteIO 描述符；槽路径下 `BackendRust` 把 ByteIO 四操作桥接为 `read_bytes`/`stage_write` 与可选 `read_source`/`write_target` 回调。

当前建盘顺序固定为：

1. 创建 disk runtime。
2. 从句柄表分配 `AK_DISK_HANDLE`。
3. 把 entry 注册进会话盘链表（只检查会话盘数上限；会话 Running 已在 `AkCreateDisk` 入口检查）。
4. 槽路径启动 read/write worker；页交付不启动 worker，只解析 `MediaSection`。
5. 发送一次 `CREATE_DISK`，消息头携带该盘句柄。失败时回滚并返回错误，AK 不自动重发。
6. 置 `Running`；在同一把建盘发布锁内把 `UINT32` 句柄写入 `*out_disk`、入队 `AkResponseDiskOnline`，再交付 `Starting` 期间缓存的事件。

会话级 event worker 在 `AkOpen` 返回前启动；建盘不再创建每盘事件线程，事件通道由该线程常驻投递 `event slot`。

建盘期间的事件交付顺序固定为：

- `Starting` 状态期间（第 3 步注册之后到第 6 步发布完成）到达的 `DeviceRemoved` / `StopRequest` 先按盘缓存，不交付给宿主。
- 第 6 步先写 `*out_disk`、入队 `AkResponseDiskOnline`，然后按驱动发布顺序交付缓存事件：同盘有 `StopRequest` 时先交付 `StopRequest`，再交付 `DeviceRemoved`。发布顺序是“先上线、再移除”。
- 一个盘的一次建盘事务最多缓存两条事件：KMDF 会话对每个盘行只保留一条 `DeviceRemoved` 和一条 `StopRequest`，新的弹出 attempt 替换未交付的旧记录。`AppKernel` 按同一规则用新 attempt 覆盖缓存里的旧 attempt；被覆盖的 attempt 已经超出驱动的 ack 窗口，迟到的 `StopResponse` 会被驱动的 attempt 号拒绝。
- 建盘失败时缓存直接丢弃，`AkCreateDisk` 只返回失败状态，不向该调用交付任何缓存事件。失败之后到达的同句柄事件随盘消亡，不再交付。
- 缓存事件在 `AkCreateDisk` 的调用线程上交付，位于写 `*out_disk` 的同一个临界区内；`AkResponseDiskOnline` 已经先入队，`AkResponseDiskRemoved` 只能在它之后入队。
- 响应队列和 `on_event` 是两条通道：`DiskOnline` 先入队，但宿主的 response 消费线程可能在 `on_event` 之后才取走它。宿主不能假设 `on_event` 执行时 response 侧已经处理完上线。

`AkResponseDiskOnline` 表示：

- `AppKernel` 的该盘 runtime 已经跑起来。
- 驱动侧 `CREATE_DISK` 已完成。
- 槽路径的读路径已具备 probe read 能力；页交付盘的 I/O 由微端口直接服务。
- 会话级事件通道已经在常驻投递（记录自带 `DiskHandle`），该盘事件会从这条链路到达。
- 如果 `ReadOnly != 0`，只读语义会由 `SCSI` 统一对系统宣告并拦截系统写请求。

它不表示：

- 系统一定已经完成盘符/磁盘管理器可见性刷新
- 系统已允许首次读写。KMDF 先完成 `PrepareReady` 请求再回复建盘成功，SCSI 的工作线程
  消费结果后置 `Ready` 并通知总线。磁盘接口出现、分区扫描和首次 I/O 成功是不同的时点。
  外部访问需确认设备身份并检查实际 I/O 结果，不自动重放失败写入。

当前宿主链路不以系统设备路径作为建盘成功判据。

### 7.2 `AkRemoveDisk`

函数：

```c
AK_STATUS AK_CALL AkRemoveDisk(
    AK_DISK_HANDLE disk);
```

固定语义：

1. 入口 lookup+pin 句柄，并取会话生命周期门的共享侧；失效句柄直接按下面的返回约定收口。
2. 将该盘置为 `Removing`；如果已经在 `Removing`，返回 `DEVICE_BUSY`，本次不碰对象；
   已经 `Closed` / 已 retire 时返回 `NOT_FOUND`。
3. 向各 worker 发停止信号，但先不 join：`REMOVE_DISK` 需要 worker 把已经提交的批走完，提前 join 会和驱动侧拆除互等。
4. 向驱动发送 `REMOVE_DISK`，并按结果重试到确定：
   - `SUCCESS` / `NOT_FOUND`：驱动侧该盘已不存在，完成；
   - `DEVICE_BUSY`、`DELETE_PENDING`、超时、取消：退避后重试；
   - 会话已经不可用：该盘对宿主不可达，按确定结果完成；
   - `INVALID_PARAMETER` / `SHARING_VIOLATION` / 其他不可重试状态：记录到
     `AkResponseDiskRemoved.Status` 后按不可达收口。
5. 停止并回收该盘 worker，关闭宿主回调闸门并等已登记回调（含必须执行的归还）返回。
   停不下来时 `AkRemoveDisk` 不返回，不会释放仍被线程引用的对象。
6. 从会话链表和句柄表 retire entry，置 `Closed`；对象内存由最后一个 pin 归还后释放。
7. 入队 `AkResponseDiskRemoved`，`Status` 只作诊断，返回 `AK_STATUS_SUCCESS`。

句柄与并发语义：

- 入口先对 `disk` 做 lookup+pin。`0` 返回 `AK_STATUS_INVALID_PARAMETER`；未知值、
  已经 remove 成功、或已被会话 sweep / `AkClose` retire 的值返回
  `AK_STATUS_NOT_FOUND`。
- 两个 remove 并发时，只有一个取得拆除权；另一个如果看到盘已处于 `Removing`，
  返回 `AK_STATUS_DEVICE_BUSY`；看到 `Closed` / 已 retire 则返回
  `AK_STATUS_NOT_FOUND`。BUSY 表示句柄仍然有效，但拆除权在别处，本次没有释放任何对象。
- 第一个 remove 成功后，句柄立即 retire：后续任何调用（包括再次 remove）都是
  `NOT_FOUND`，不会访问已释放内存。
- 如果 remove 等会话门期间 sweep 已经完成了对它的拆除，本次返回
  `AK_STATUS_NOT_FOUND`，不会再执行一次 teardown。

取得拆除权的调用成功返回后保证：

- 该盘的后台线程已经退出。
- `disk_ctx` 不会再被访问。
- 宿主可以安全释放该盘介质对象和 staged write 记录。
- 句柄已经失效；对象内存可能被并发的只读查询 pin 短暂保活，但宿主看不到差别，
  也不应再保存或复用该句柄。

返回 `AK_STATUS_DEVICE_BUSY` 的并发调用不提供这些保证：句柄仍有效，拆除仍在另一个
调用者手里。

驱动侧的错误只出现在 `AkResponseDiskRemoved` 的 `Status` 里，宿主不要按它保留
盘句柄，也不要释放第二次。会话不可用时按该盘不可达收口，但 SCSI 里的单元
可能仍然存在。KMDF 关闭会话时逐盘执行 `RemoveUnit`，最后句柄清理也会触发这条收尾路径。

### 7.3 `AkNotifyDiskDataChanged`

函数：

```c
AK_STATUS AK_CALL AkNotifyDiskDataChanged(
    AK_DISK_HANDLE disk);
```

固定语义：

- 这是一条应用→驱动的显式通知，只表达“该盘底层内容已被别处改动”。
- 它不创建新事件，不删除盘，不重建盘，也不替代 `AkRemoveDisk`。
- 当前版本只支持单一变化类型：`data_changed`。
- `AppKernel` 不理解 `smid`、共享组或 sibling 集合；宿主必须先自己确定目标盘，再按盘调用这条 API。

入口约束：

- `disk` 不能为 `0`（返回 `AK_STATUS_INVALID_PARAMETER`）。
- 入口先 lookup+pin；句柄已 remove 成功或被会话 sweep/close retire 时返回
  `AK_STATUS_NOT_FOUND`，不会访问旧对象。
- 该盘必须仍处于 `AkStateRunning`；否则返回 `AK_STATUS_DEVICE_NOT_READY`。
- 调用期间只持有盘句柄 pin：盘 entry 与 `disk->Session` 由 pin 保活，盘 entry
  自己持有的一份会话引用保证 close 不会在这次调用归还前销毁 transport/队列。
  本入口不取会话生命周期门，避免宿主在 worker 回调栈上同步调用时与 close
  的 worker join 互等。
- `transport` 未就绪或该盘在驱动侧不存在时，调用直接失败。

成功后保证：

- `AppKernel` 已把 `NotifyDataChanged` 同步下发给下层驱动链。
- 后续是否以及何时被系统侧感知，由 `SCSI Unit Attention` 与系统探测路径共同决定。

### 7.4 `AkQueryDiskState` / `AkQueryDiskStats`

函数：

```c
AK_STATUS AK_CALL AkQueryDiskState(
    AK_DISK_HANDLE disk,
    AK_DISK_STATE* out_state);

AK_STATUS AK_CALL AkQueryDiskStats(
    AK_DISK_HANDLE disk,
    AK_DISK_STATS* out_stats);
```

`AK_DISK_STATE`：

```c
typedef struct AK_DISK_STATE {
    AK_LIFECYCLE_STATE Lifecycle;
    UINT64 DiskRuntimeId;
    AK_STATUS LastError;
} AK_DISK_STATE;
```

字段含义：

| 字段 | 含义 | 备注 |
| --- | --- | --- |
| `Lifecycle` | 当前盘 runtime 生命周期 | 取值见 `AK_LIFECYCLE_STATE` |
| `DiskRuntimeId` | `AppKernel` 为该盘分配的 session 内运行时唯一编号 | 不是盘句柄的别名 |
| `LastError` | 最近一次盘级错误状态 | 常用于盘级 `Broken` 排查 |

`AK_DISK_STATS`：

```c
typedef struct AK_DISK_STATS {
    UINT64 ReadSlotPosts;
    UINT64 ReadSlotCompletions;
    UINT64 ReadAckCommands;
    UINT64 WriteSlotPosts;
    UINT64 WriteSlotCompletions;
    UINT64 WriteAckFlushes;
    UINT64 WriteAckRanges;
    UINT64 WriteAckRangeFailures;
} AK_DISK_STATS;
```

字段含义：

| 字段 | 含义 | 备注 |
| --- | --- | --- |
| `ReadSlotPosts` | 已成功投出的 `READ_BATCH` 批数 | 一条命令同时带上一批 ack 和本批读槽 |
| `ReadSlotCompletions` | 已结算的 `READ_BATCH` 批数 | 包含超时冲刷时事件数为 `0` 的那一次 |
| `ReadAckCommands` | 保留字段 | 读 ack 已并入 `READ_BATCH`，当前实现不再单独累加，恒为 `0` |
| `WriteSlotPosts` | 已成功投出的 `WRITE_BATCH` 批数 | 表示写批预投成功次数 |
| `WriteSlotCompletions` | 已结算的写槽数 | 每个填充槽累加一次，不是批数 |
| `WriteAckFlushes` | 保留字段 | 写 ack 已并入 `WRITE_BATCH`，当前实现不再累加，恒为 `0` |
| `WriteAckRanges` | 保留字段 | 写 ack 已并入 `WRITE_BATCH`，当前实现不再累加，恒为 `0` |
| `WriteAckRangeFailures` | 保留字段 | 写 ack 已并入 `WRITE_BATCH`，当前实现不再累加，恒为 `0` |

这些统计主要用于：

- 吞吐观测
- 挂死定位
- ACK 路径排查
- 验证 worker 是否真的在跑

失效语义：

- 两个查询入口都先 lookup+pin。`0` 返回 `AK_STATUS_INVALID_PARAMETER`；
  句柄已 remove 成功或已被会话 sweep/close retire 时返回 `AK_STATUS_NOT_FOUND`。
- remove 进行中时查询可以正常返回 `Removing`；已经持有 pin 的查询也可能读到
  `Closed` 快照。retire 之后的新调用返回 `AK_STATUS_NOT_FOUND`。
- 查询不取会话生命周期门，不会排在 sweep/close 后面；对象由 pin 保活，
  session 由 close 在释放前等待 pin 归零保活。

### 7.5 `AkQueryDiskWaitState`

函数：

```c
AK_STATUS AK_CALL AkQueryDiskWaitState(
    AK_DISK_HANDLE disk,
    AK_DISK_WAIT_STATE* out_state);
```

用途：当 `AppKernel` 停在一个“按设计应当完成”的等待里（`REMOVE_DISK` 退避重试、
worker join、宿主回调排空、会话清扫），另一个线程可以用这个只读探针读出当前
阶段与相关计数。它不参与任何控制流，也不会改变等待/拆除语义。

这是**诊断接口**：结果只能用于观察、日志和问题定位，**不得用于驱动恢复、重试、
拆除或任何自动决策**。恢复策略必须继续由既有的生命周期入口和错误返回值决定。

`AK_DISK_WAIT_STAGE`：

```c
typedef enum AK_DISK_WAIT_STAGE {
    AkDiskWaitStageIdle = 0,
    AkDiskWaitStageRemoveDiskRetry = 1,
    AkDiskWaitStageStopWorkersJoin = 2,
    AkDiskWaitStageHostCallbackDrain = 3,
    AkDiskWaitStageStopWorkersRejoin = 4,
    AkDiskWaitStageSessionSweep = 5,
    AkDiskWaitStageTeardown = 6
} AK_DISK_WAIT_STAGE;
```

| 数值 | 阶段 | 含义 |
| --- | --- | --- |
| 0 | `AkDiskWaitStageIdle` | 当前没有等待阶段的盘级记录 |
| 1 | `AkDiskWaitStageRemoveDiskRetry` | `AkRemoveDisk` 正在重试 `REMOVE_DISK`（BUSY / DELETE_PENDING / 超时 / 取消等） |
| 2 | `AkDiskWaitStageStopWorkersJoin` | 停机 join 全部 worker；无期限，worker 不退出就不返回 |
| 3 | `AkDiskWaitStageHostCallbackDrain` | worker join 后已关闭宿主回调闸门，正在等已登记回调（含必须执行的归还）返回 |
| 4 | `AkDiskWaitStageStopWorkersRejoin` | 保留编号；当前实现不进入该阶段（没有第二次 join） |
| 5 | `AkDiskWaitStageSessionSweep` | 保留编号；当前实现不设置该阶段（会话 sweep 逐盘复用 teardown / join / drain） |
| 6 | `AkDiskWaitStageTeardown` | 单盘拆除已进入 `AkDiskTeardown`（`AkRemoveDisk` 或 `DeviceRemoved`） |

阶段数值稳定，宿主可以按数值做映射或记录；不要依赖枚举的内存布局重新编号。

`AK_DISK_WAIT_STATE`：

```c
typedef struct AK_DISK_WAIT_STATE {
    AK_DISK_WAIT_STAGE Stage;
    UINT32 DiskHandle;
    UINT32 ClientToken;
    UINT32 Generation;
    UINT64 StageStartTick;
    UINT64 StageElapsedMs;
    UINT32 HostCallbacksActive;
    UINT32 WorkersTotal;
    UINT32 WorkersRemaining;
} AK_DISK_WAIT_STATE;
```

| 字段 | 含义 | 备注 |
| --- | --- | --- |
| `Stage` | 查询瞬间的阶段 | `Idle` 表示没有进行中的盘级等待 |
| `DiskHandle` | 该阶段记录的盘句柄 | 与调用方传入的盘句柄一致；查询时直接填当前盘的句柄 |
| `ClientToken` | 该盘建盘时传入的关联 token | 与 `AK_DISK_PARAMS.ClientToken` 一致 |
| `Generation` | 阶段切换序号 | 每次进入一个新的非 `Idle` 阶段时递增；回到 `Idle` 不递增。用于判断两次快照之间是否发生过切换 |
| `StageStartTick` | 当前阶段开始时的 `GetTickCount64()` | 单位毫秒；`Idle` 时保留上一次的值 |
| `StageElapsedMs` | 查询时计算的阶段已持续时间 | 单位毫秒；`Idle` 时为 `0` |
| `HostCallbacksActive` | 已登记但尚未返回的宿主回调数 | 包含必须执行的归还类回调 |
| `WorkersTotal` | 进入停机 join 时的读/写 worker 配置数 | 页交付盘为 `0` |
| `WorkersRemaining` | 其中尚未 join 成功的 worker 数 | 每 join 完一个 worker plane 递减 |

调用约束与返回：

- 入口先 lookup+pin；整个快照期间 pin 都持有。`0` 返回
  `AK_STATUS_INVALID_PARAMETER`；句柄已 remove 成功或已被会话 sweep/close
  retire 时返回 `AK_STATUS_NOT_FOUND`。查询不会解引用已释放的旧值。
- 共享锁使用 try-lock：如果 teardown 恰好持有盘锁，查询立即返回
  `AK_STATUS_DEVICE_NOT_READY`，不会排在可能挂死的拆除流程后面。
- teardown 已 retire entry、但调用方在此前已经 pin 住的窗口里，本次查询仍可返回
  阶段快照；retire 之后的新调用返回 `AK_STATUS_NOT_FOUND`。
- 本函数不取会话生命周期门，因此诊断不会被 sweep/close 的独占门挡住。
- 各字段分别原子读取，跨字段不保证属于同一瞬间；`Generation` 变化说明快照
  期间发生过阶段切换，必要时重新读取。
- 该接口不会输出日志，也不会在等待循环里逐次写日志；写入只发生在等待入口、
  阶段切换和 worker join 完成时。

## 8. 宿主必须实现的 `AK_DISK_OPS`

`AppKernel` 不持有介质，它只回调宿主：

```c
typedef struct AK_DISK_OPS {
    AK_STATUS(AK_CALL* read_bytes)(
        void* disk_ctx,
        const AK_READ_OP* op,
        void* out_buffer,
        UINT32* out_data_length);

    void* (AK_CALL* acquire_write_slot_buffer)(
        void* disk_ctx,
        UINT32 capacity);

    VOID (AK_CALL* release_write_slot_buffer)(
        void* disk_ctx,
        void* buffer,
        UINT32 capacity);

    AK_STATUS(AK_CALL* stage_write)(
        void* disk_ctx,
        const AK_WRITE_OP* op,
        void* slot_buffer,
        UINT32 slot_capacity,
        const void* data_buffer,
        UINT32 data_length,
        void** out_replacement_buffer);

    AK_EVENT_RESULT(AK_CALL* on_event)(
        void* disk_ctx,
        const AK_DISK_EVENT* event_record);

    VOID (AK_CALL* write_event_finished)(
        void* disk_ctx,
        UINT64 event_id,
        AK_STATUS status);

    AK_STATUS(AK_CALL* read_source)(
        void* disk_ctx,
        const AK_READ_OP* op,
        const void** out_source,
        UINT32* out_data_length);

    VOID(AK_CALL* release_read_sources)(
        void* disk_ctx,
        UINT32 lease_count);

    AK_STATUS(AK_CALL* write_target)(
        void* disk_ctx,
        const AK_WRITE_OP* op,
        void** out_target);

    VOID(AK_CALL* release_write_targets)(
        void* disk_ctx,
        UINT32 target_count);
} AK_DISK_OPS;
```

十个回调按用途分三组：

| 组 | 回调 | 是否必须 |
| --- | --- | --- |
| 拷贝路径（仅槽路径） | `read_bytes`、`stage_write` | `PageDelivery=0` 时必须 |
| 写槽缓冲（仅槽路径） | `acquire_write_slot_buffer`、`release_write_slot_buffer` | `PageDelivery=0` 时必须；走暂存写时 `AppKernel` 会调用 |
| 写终态（仅槽路径） | `write_event_finished` | `PageDelivery=0` 时必须；每笔进入终态的写事件恰好一次；移除/关闭不保证逐事件回调 |
| 直通路径（仅槽路径） | `read_source` + `release_read_sources`、`write_target` + `release_write_targets` | 可选；成对提供，`write_target` 与 `release_write_targets` 由建盘入口强制配对 |
| 事件 | `on_event` | 两种模式都必须 |

`disk_ctx` 与盘句柄是两套独立的生命周期：

- 盘句柄是 AppKernel 分配的 `UINT32` id，由句柄表 + pin/retire 管理。
- `disk_ctx` 是宿主私有指针，AppKernel 只存储并原样回传，不查表、不参与 pin。
- `disk_ctx` 的有效期仍由“worker join + 宿主回调闸门”保证：`AkRemoveDisk` /
  `AkClose` 返回后不会再有后台线程或回调访问它。即使某个只读查询 pin 让盘对象
  内存多存活了一会儿，也不会延长 `disk_ctx` 的契约。

盘级事件记录：

```c
typedef enum AK_DISK_EVENT_TYPE {
    AkDiskEventReserved0 = 0,
    AkDiskEventDeviceRemoved = 1,
    AkDiskEventStopRequest = 2,
    AkDiskEventStopResult = 3
} AK_DISK_EVENT_TYPE;

typedef struct AK_DISK_EVENT {
    AK_DISK_EVENT_TYPE Type;
    UINT64 DiskRuntimeId;
    /* StopRequest 和 StopResult 共用本次 attempt 号；DeviceRemoved 为 0。 */
    UINT32 Flags;
    AK_STATUS Status;
} AK_DISK_EVENT;
```

回调参数语义：

| 参数 | 出现位置 | 含义 | 备注 |
| --- | --- | --- | --- |
| `disk_ctx` | 全部回调 | 宿主自有介质对象指针 | 由 `AkCreateDisk` 原样透传 |
| `out_buffer` | `read_bytes` | 需要写入读结果的输出缓冲区 | 宿主负责填充 |
| `out_data_length` | `read_bytes` | 需要回填的实际返回字节数 | 当前实现要求与请求长度匹配 |
| `capacity` | `acquire_write_slot_buffer`、`release_write_slot_buffer` | 本次交接的缓冲容量 | 取自 `YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE + Fragment.DataLength`，不是固定的 `WriteSlotBytes` |
| `slot_buffer` | `stage_write` | `AppKernel` 交出的一块整槽缓冲（头 + 载荷） | 成功即归宿主所有，见 8.2 |
| `slot_capacity` | `stage_write` | `slot_buffer` 的容量 | 与 `acquire_write_slot_buffer` 收到的 `capacity` 相同 |
| `data_buffer` | `stage_write` | 当前 write fragment 数据载荷 | 一定落在 `slot_buffer` 内部 |
| `data_length` | `stage_write` | 当前 write fragment 数据长度 | 与 `AK_WRITE_OP.DataLength` 相同 |
| `out_replacement_buffer` | `stage_write` | 交回一块同容量替换缓冲 | `NULL` 表示宿主自行保留 |
| `event_record` | `on_event` | 单盘事件 | `StopRequest`、`StopResult` 或 `DeviceRemoved` |

### 8.1 读：`read_bytes` 与 `read_source`

`read_bytes` 职责：

- 返回宿主当前“对系统可见”的读视图。

这句话的实际含义是：

- 不能只读介质。
- 如果请求区间命中了尚未最终裁决的 staged write，必须先覆盖 staged 数据。
- 未命中的区域再回落到介质。

也就是宿主自己负责 overlay read view。

`AK_READ_OP`：

```c
typedef struct AK_READ_OP {
    UINT64 DiskRuntimeId;
    UINT64 EventId;
    UINT64 Lba;
    UINT64 OffsetBytes;
    UINT32 BlockCount;
    UINT32 DataLength;
    UINT32 Flags;
} AK_READ_OP;
```

字段含义：

| 字段 | 含义 | 备注 |
| --- | --- | --- |

| `DiskRuntimeId` | 当前读请求所属 `AppKernel` 盘 runtime 编号 | 可用于日志和宿主内部关联 |
| `EventId` | 当前系统读事件编号 | 宿主通常只用于日志、排查和关联，不需要自行完成它 |
| `Lba` | 本次读请求起始逻辑块地址 | 单位是逻辑块，不是字节 |
| `OffsetBytes` | 本次读请求相对磁盘起点的字节偏移 | 当前实现满足 `OffsetBytes == Lba * SectorSize` |
| `BlockCount` | 本次读请求覆盖的逻辑块数 | 与 `DataLength`、`SectorSize` 对应 |
| `DataLength` | 本次请求要读取的字节数 | 宿主应按这个长度返回数据 |
| `Flags` | 读请求标志位 | 当前保留，按 `0` 处理即可 |

`read_bytes` 返回要求：

- 成功时返回 `AK_STATUS_SUCCESS`
- 同时写出 `*out_data_length`
- 当前实现要求返回的长度与本次请求匹配，不匹配时这次读按失败结算

`read_source` 是可选快路径，职责只有一条：告诉 `AppKernel` 这段数据已经在介质里，
可以直接从媒体内存拷到 SRB。

```c
AK_STATUS(AK_CALL* read_source)(
    void* disk_ctx,
    const AK_READ_OP* op,
    const void** out_source,
    UINT32* out_data_length);
```

返回约定：

| 返回值 | 含义 | `AppKernel` 的处理 |
| --- | --- | --- |
| `AK_STATUS_SUCCESS` | `*out_source` 指向 `DataLength` 字节可直读的媒体内存 | 把该地址写进 ack，微端口结算 ack 时从那里拷进 SRB，同时记一笔租约 |
| `AK_STATUS_NOT_SUPPORTED` | 本次给不出地址：staging 覆盖了这段、媒体不暴露缓冲、或与直写冲突 | 回落到 `read_bytes` 拷贝 |
| 其他状态 | 宿主侧错误 | 本次读按失败结算，不回落 |

返回 `AK_STATUS_SUCCESS` 但 `*out_source` 为空或 `*out_data_length` 与 `DataLength` 不符时，`AppKernel`
按 `AK_STATUS_NOT_SUPPORTED` 处理并回落到 `read_bytes`，不会丢掉这次读。

`release_read_sources(disk_ctx, lease_count)` 归还租约：

- 每次成功的 `read_source` 记一笔租约。
- `AppKernel` 在携带这些 ack 的 `READ_BATCH` 最终完成后调用一次，`lease_count` 是这批里直读的条数。
  异步提交仍在等待时必须保持源地址有效。驱动消费完直读 ACK 即可交回空批，无需等待下一笔读。
- 租约存在期间，宿主必须保证这段媒体内存不被提交写覆盖，也不能被重新映射或释放。
- 不能只实现 `read_source` 而不实现 `release_read_sources`；不实现时直接不要提供 `read_source`。

读直通只对能稳定给出指针的介质有意义。`DiskCallbacks::source_ptr` 默认返回 `None`，只有背后是一段固定映射且当前允许直通的 Slot 介质（例如稠密内存盘、可写 RAW 映射）才返回地址；稀疏盘、未映射文件、网络盘与插件盘走 `read_bytes` 拷贝；Page 盘不走这些数据面回调。

### 8.2 写：`stage_write` 与 `write_target`

`AK_WRITE_OP`：

```c
typedef struct AK_WRITE_OP {
    UINT64 DiskRuntimeId;
    UINT64 EventId;
    UINT32 Seq;
    UINT32 TotalSeq;
    UINT64 Lba;
    UINT64 OffsetBytes;
    UINT32 ByteOffsetInWrite;
    UINT32 DataLength;
    UINT32 Flags;
} AK_WRITE_OP;
```

字段含义：

| 字段 | 含义 | 备注 |
| --- | --- | --- |

| `DiskRuntimeId` | 当前写 fragment 所属 `AppKernel` 盘 runtime 编号 | 可用于日志和宿主内部关联 |
| `EventId` | 一笔系统 write 的事件编号 | 同一笔系统写的所有 fragment 共用同一个 `EventId` |
| `Seq` | 当前 fragment 在该笔系统写中的序号 | 范围是 `[0, TotalSeq)` |
| `TotalSeq` | 该笔系统 write 总共会拆成多少个 fragment | 宿主可据此判断何时收齐 |
| `Lba` | 当前 fragment 的起始逻辑块地址 | 单位是逻辑块 |
| `OffsetBytes` | 当前 fragment 相对磁盘起点的字节偏移 | 单位字节 |
| `ByteOffsetInWrite` | 当前 fragment 在整笔系统写中的字节偏移 | 不是相对磁盘起点的偏移 |
| `DataLength` | 当前 fragment 数据长度 | 与 `stage_write` 的 `data_length` 一致 |
| `Flags` | 写请求标志位 | 当前保留，按 `0` 处理即可 |

`AppKernel` 对每个写 fragment 按固定顺序选一条路径：

1. 宿主提供了 `write_target` 时先问它。返回 `AK_STATUS_SUCCESS` 且 `*out_target` 非空，
   本次走直写：不调用 `stage_write`，载荷留在写批缓冲里，由微端口在结算 ack 时拷进媒体。
2. 否则走暂存：`acquire_write_slot_buffer` 要一块缓冲，`AppKernel` 把整槽（头 + 载荷）
   拷进去，再把 `data_buffer` 指向其中载荷位置调用 `stage_write`。

`stage_write` 的交接契约：

- `slot_buffer` 在成功返回后归宿主所有，`AppKernel` 不再读写它。
- 成功时同时交出 `*out_replacement_buffer`：一块容量相同、供下一笔写使用的缓冲。
  它由 `AppKernel` 立即用 `release_write_slot_buffer` 还给宿主，池的进出正好抵消。
- 返回非 `AK_STATUS_SUCCESS` 时 `slot_buffer` 仍归 `AppKernel`，由它调用 `release_write_slot_buffer` 归还。
- `data_buffer` 一定落在 `slot_buffer` 内，宿主可以用 `(uintptr_t)data_buffer - (uintptr_t)slot_buffer`
  算出载荷偏移，不必再拷贝一次。
- `data_buffer` / `data_length` 描述的是这笔 fragment 的载荷，不含槽头。
- 宿主是否把整槽直接当作暂存记录，由宿主自己决定；`AppKernel` 只要求 `data_length` 字节的载荷可读。

`write_target(disk_ctx, op, out_target)` 的返回约定：

| 返回值 | 含义 | `AppKernel` 的处理 |
| --- | --- | --- |
| `AK_STATUS_SUCCESS` 且 `*out_target` 非空 | 这段 fragment 可以直接写进媒体该地址 | 走直写，记一笔占用，ack 带上目标地址 |
| `AK_STATUS_NOT_SUPPORTED` | 给不出可写地址：媒体不暴露、staged 记录覆盖该段、或与读租约冲突 | 回落到 `acquire_write_slot_buffer` + `stage_write` |
| 其他状态 | 宿主侧错误 | 这笔 fragment 按失败结算，不回落 |

返回 `AK_STATUS_SUCCESS` 但 `*out_target` 为空时，`AppKernel` 同样按 `AK_STATUS_NOT_SUPPORTED`
处理，回落到 `acquire_write_slot_buffer` + `stage_write`。

`release_write_targets(disk_ctx, target_count)` 收回占用：

- 每次成功的 `write_target` 占一笔，`target_count` 是本次要归还的条数。
- 投递成功的写批在**批完成**时归还，即微端口已经拷完这批 ack 对应的载荷。
- 投递不成功或盘在关闭中的批，在批上下文销毁时连同未投出的部分一起归还。
- 占用存在期间，宿主不能让读租约覆盖同一段媒体内存。`BackendRust` 用
  `media_readers` / `direct_writes` 两个计数互相退让实现这一点，可以作为参考。

一笔系统写可以同时有直写 fragment 和暂存 fragment：能否走直写是按 fragment 判定的。

### 8.3 写终态：`write_event_finished`

```c
VOID(AK_CALL* write_event_finished)(
    void* disk_ctx,
    UINT64 event_id,
    AK_STATUS status);
```

- 每笔进入终态的写事件恰好调用一次。触发点是驱动在 `WRITE_BATCH_RESULT.Closed[]`
  里给出该事件的 `{EventId, Status}`：原始 WRITE SRB 的结果已经确定，所有已经发出去的分片
  都已被应用 ack 消费，未发出的分片不会再发。
  - `status == AK_STATUS_SUCCESS`：全部已发分片成功且系统写请求成功，宿主提交该
    `EventId` 的整个 staging。
  - 其他状态（负 NTSTATUS）：该事件已失败（某个分片失败、SRB 失败、未发完即被取消），
    宿主回滚/丢弃整个 staging；不再有该事件的 fragment 被 stage。
- 终态由驱动给出：`AppKernel` 不再按自己收到的 seq 推断成败，宿主也不得这样做。
  SCSI 保证 `Closed[]` 后不再交付同一 `EventId` 的分片，宿主无须保存历史编号。
- 本地记录首错后，后续分片只回失败 ack。已经进入回调的分片仍可返回。
  宿主按整个事件回滚 staging。已经完成的 DIRECT 拷贝无法通过此回调撤销。
- 隐式前提：分片被 ack 意味着该分片的 `stage_write` 已经返回，驱动只在收到 ack
  之后才结算它，所以 `closed` 一定排在所有已发分片的 `stage_write` 之后。
- 非法槽头：`EventId`/`Seq`/`DiskHandle` 仍可解析时，按 `SeqCount=1` 回一条失败 ack，
  事件不在这里合成终态，由驱动按失败 SRB 的 `closed` 收口；`EventId == 0` 或
  `DiskHandle` 不匹配等无法归属的槽头把该盘置 `Broken`。
- 磁盘移除/关闭不保证逐事件终态回调：`AppKernel` 直接释放未收口记录，宿主靠
  `DeviceRemoved` / close 清理 staging，不能等“所有未决写都补齐回调”。
- 回调在 `AppKernel` 的写 worker 上执行（处理批结果时）；宿主不得假设线程亲和；回调
  不应阻塞，需要写回介质时交给宿主自己的提交线程。
- 只有槽路径有写事件：页路径在单元 page worker 里完成读写，不产生 `EventId`，也不会
  调用 `write_event_finished`。宿主不实现它时，`stage_write` 的暂存数据没有提交点；
  槽路径必须提供。

### 8.4 `on_event`

职责：

- 接收盘级事件。只有 `StopRequest` 使用回调返回值。

固定要求：

- 它是单盘级驱动→应用主动面，不走 response，也不走 session notice。
- 事件通道是会话级的：每会话最多一个挂起 `POST_EVENT_SLOT`，`YUMEDISK_DISK_EVENT` 自带 `DiskHandle`，`AppKernel` 按这条线协议记录里的 `DiskHandle` 路由到对应盘的 `on_event`。驱动侧没有每盘事件线程；`AppKernel` 也按会话维护一个 event worker。
- 回调**同步执行**：除建盘 `Starting` 窗口外，`AppKernel` 不排队、不延后、不替宿主保存事件。`Starting` 窗口内到达的 `DeviceRemoved` / `StopRequest` 按 §7.1 的建盘发布顺序缓存到 `DiskOnline` 之后交付。宿主要尽快返回。
- `AkDiskEventStopResult = 3` 由 AK 本地生成，不增加驱动事件或 IOCTL。FFI 枚举必须同步声明该值。
- 返回值：

  ```c
  typedef enum AK_EVENT_RESULT {
      AkEventHandled = 0,
      AkEventNotHandled = 1,
      AkEventFailed = 2
  } AK_EVENT_RESULT;
  ```

- `AkDiskEventStopRequest`：驱动已排空在途写，请宿主做可逆准备。
  - 确保已确认写可保留、后续 I/O 能继续服务。不得拆盘、销毁介质或启动与正常写无序竞争的写回。
  - 返回 `AkEventHandled` 同意弹出。AK 在回调返回后尝试提交一次 `StopResponse`，不因本地判断已过期而跳过。
  - `AkEventNotHandled` 表示拒绝，`AkEventFailed` 表示处理失败。两者都保留盘和句柄。
- `AkDiskEventStopResult`：每次已交付的 `StopRequest` 都在同一线程配对一次结果，沿用 `DiskRuntimeId` 和 `Flags`（attempt）。返回值忽略。
  - **`AkEventHandled` 且 `Status == AK_STATUS_SUCCESS`** 表示 SCSI 已提交移除，本盘不会恢复 `Ready`。AK 已关闭普通回调入口并通知数据线程退出。可以开始不影响在途访问的清理。
  - 对拒绝或准备失败，零只表示驱动已收到答复。任何非零结果（过期、提交被取消、传输失败等）都应撤销本次准备。并发关闭或移除仍优先。
  - 提交后仍可能有已准入的读回调、DIRECT 租约归还和页访问。介质和 `disk_ctx` 要保留到 `DeviceRemoved` 或主动拆除完成。
  - 准备与结果回调共用一次准入。并发关闭或主动移除会等二者退出；不保证另有 `DeviceRemoved`。交付前已失效、被替换或写栅栏失败的请求没有这对回调。
- `AkDiskEventDeviceRemoved`：系统把该盘在系统侧的设备移除了，等同于冷拔。
  - 回调是**句柄的最后一次使用**：在回调里取走 staging、释放宿主资源；
  - 没有 ack，返回值被忽略；AppKernel 在调用回调前已经停掉数据面并排空已进入的宿主
    回调，回调返回后只完成 retire 和 `DiskRemoved` 应答，句柄立即失效；
  - 宿主不需要再调用 `AkRemoveDisk`。
  - 它与 `AkResponseDiskRemoved` 不是同一件事：`AkDiskEventDeviceRemoved` 是驱动
    上报的系统移除事件，走 `on_event` 回调；`AkResponseDiskRemoved` 是盘拆除完成
    后 AppKernel 入队的应答。系统移除收尾时 AppKernel 也会入队
    `AkResponseDiskRemoved`，但事件本身不经过 response 队列。
- KMDF 优先交付待处理的 `StopRequest`，等待应答最多 3 秒，并受本次弹出请求剩余时间限制。
  预算包含排队和 AK 等待写 worker 的时间。已进入的宿主回调不能被抢占，超时后返回的批准无效。
  以 `DeviceRemoved` 确认移除。
- 宿主必须提供这条回调，即使只做日志。

### 8.5 并发要求

槽路径下这九个回调都可能与同盘其他回调并发交错，也可能与 `release_*` 回调并发。
`on_event` 通常在会话事件线程上同步执行，与数据面 worker 并发，同一盘的 `on_event`
不并发。建盘 `Starting` 窗口缓存的事件在 `AkCreateDisk` 线程上交付，因此该盘的
`on_event` 可能与另一条盘在事件线程上的 `on_event` 并发；宿主按跨盘并发处理回调，
不要假设 `on_event` 全局单线程。

宿主必须自己保证：

- 介质锁无误
- staged write 记录无误
- overlay 读视图无误
- LBA overlap 策略无误
- 媒体指针在租约期间不被移动、重映射或释放
- `on_event` 不和宿主自己的盘销毁/控制路径打架

`AppKernel` 不帮你做这些策略层决策。

已知代价：会话事件线程单线程，一个盘的慢回调会延迟其他盘的事件。

### 8.6 回调内禁止事项

为了避免把 `AppKernel` worker 自己卡死，宿主回调里不要做这些事：

- 不要在任一回调里调用 `AkClose`
- 不要在任一回调里调用 `AkRemoveDisk`
- 不要在回调里同步调用 `AkNotifyDiskDataChanged`：
  这个入口不取会话生命周期门，但仍会发起同步控制命令；而并发 `AkClose`
  会等 worker join，回调里再做长等待会把关闭流程整体拖长。把动作排队到回调之外执行。
- 不要在回调里长时间等待宿主自己的全局控制锁
- 不要把磁盘文件枚举、驱动安装、CLI 交互塞进回调

`StopRequest` 和 `StopResult` 只处理本次可逆准备及其结果，不在回调内执行控制命令、等待下一事件或跨回调持锁。

回调应该只做：

- 介质访问
- staged write 记录维护
- 轻量事件转发或异步唤醒
- 必要的轻量日志

## 9. 事件模型

`AppKernel` 当前公开三条事件语义，不再把它们混在一个旧 `AkEvent` 里：

- `AK_RESPONSE`
  - 承接宿主主动发起流程后的结果返回。
- `AK_SESSION_NOTICE`
  - 承接 session 级异步通知。
- `AK_DISK_EVENT`
  - 承接单盘级驱动事件和 AK 生成的答复提交结果。

### 9.1 `AK_RESPONSE`

结构：

```c
typedef enum AK_RESPONSE_TYPE {
    AkResponseDiskOnline = 0,
    AkResponseDiskRemoved = 1
} AK_RESPONSE_TYPE;

typedef struct AK_RESPONSE {
    AK_RESPONSE_TYPE Type;
    UINT32 DiskHandle;
    UINT32 ClientToken;
    UINT64 DiskRuntimeId;
    UINT64 EventId;
    UINT32 TotalSeq;
    UINT32 Flags;
    AK_STATUS Status;
} AK_RESPONSE;
```

固定要求：

- `AkResponseDiskOnline`
  - 表示该盘 runtime 已启动，且 `CREATE_DISK` 已完成。
- `AkResponseDiskRemoved`
  - 表示该盘删除已完成；`Status` 是 `REMOVE_DISK` 的结果，可能带错误码。
  - 它是拆除完成的应答，不是驱动事件：应用请求删除、会话关闭 sweep 和系统移除收尾
    都会在 retire 后入队这一条；系统移除本身通过 `AkDiskEventDeviceRemoved` 回调
    先通知宿主。

写事件的最终结果不再走 response；宿主通过 `write_event_finished` 回调收到一次终态通知。

### 9.2 `AK_SESSION_NOTICE`

结构：

```c
typedef enum AK_SESSION_NOTICE_TYPE {
    AkSessionNoticeBroken = 0
} AK_SESSION_NOTICE_TYPE;

typedef struct AK_SESSION_NOTICE {
    AK_SESSION_NOTICE_TYPE Type;
    UINT32 Flags;
    AK_STATUS Status;
} AK_SESSION_NOTICE;
```

固定要求：

- 当前最小流程只定义 `AkSessionNoticeBroken`。
- 响应或通知队列满时，会话立即置 `Broken`、清 `TransportReady`，并尽力投递一条 Broken notice；宿主不能再把未收到的生命周期响应当成“稍后还会来”。
- `AkSessionNoticeBroken` 只保证“当前 session 已失效”。
- 它不保证每笔未完成写都会再收到一次 `write_event_finished`。
- 宿主不能等待“所有未决写都被补齐最终回调”再退出。

### 9.3 `AK_DISK_EVENT`

结构：

```c
typedef enum AK_DISK_EVENT_TYPE {
    AkDiskEventReserved0 = 0,
    AkDiskEventDeviceRemoved = 1,
    AkDiskEventStopRequest = 2,
    AkDiskEventStopResult = 3
} AK_DISK_EVENT_TYPE;

typedef struct AK_DISK_EVENT {
    AK_DISK_EVENT_TYPE Type;
    UINT64 DiskRuntimeId;
    /* StopRequest 和 StopResult 共用本次 attempt 号；DeviceRemoved 为 0。 */
    UINT32 Flags;
    AK_STATUS Status;
} AK_DISK_EVENT;
```

固定要求：

- 它是单盘级驱动→应用主动面，不走 response，也不走 session notice。
- `DeviceRemoved`、`StopRequest` 来自会话事件通道；`StopResult` 是 AK 在提交答复后本地生成的配对结果。
- `AkDiskEventDeviceRemoved` 表示系统移除了该盘的设备；AppKernel 在回调前已停数据面并排空回调，回调是句柄的最后一次使用，返回后完成 retire。
- `AkDiskEventStopRequest` 与 `AkDiskEventStopResult` 用同一 `DiskRuntimeId` 和 `Flags` 配对。只有同意加成功结果表示已提交移除，见 §8.4。
- `AkDiskEventReserved0` 只保留编号，不承载语义。

## 10. 写路径语义

`AppKernel` 的写路径已经固定为两条，按 fragment 选择：

- 直写：宿主通过 `write_target` 给出媒体地址，载荷在微端口结算 ack 时直接拷进媒体。
- 暂存：宿主通过 `stage_write` 收下载荷，等最终裁决后才落到介质。

完整顺序：

1. `AppKernel` 收到 `WRITE_BATCH` 里的写槽。
2. 对该 fragment 调 `write_target`；成功就直接把目标地址放进 ack，槽缓冲留在批里，
   微端口在结算 ack 时把载荷拷进媒体。
3. 给不出地址时调 `stage_write`，把整槽交给宿主暂存，并**立即**把该 fragment 的 ack
   放进该 worker 下一批 `WRITE_BATCH` 的请求体（`AckCount` 非 `0`）。
4. 微端口在投递该批写槽前先结算这些 ack；每个 ack 的完成码写在
   `WRITE_BATCH_RESULT.AckStatus[]`（每项 2 bit：0 已结算、1 事件已不在、2 无效、
   3 未尝试），宿主用 `YUMEDISK_WRITE_ACK_STATUS_GET` 按请求里的 ack 序号读取。
   这些码只用于发现协议违规（码 2 记一次协议失败），staging 的提交/回滚只看
   `Closed[].Status`。`WRITE_BATCH` 的批状态只表达命令是否被受理：非
   `STATUS_SUCCESS` 表示一项都没生效（没有 ack 结算、没有槽填充）；`STATUS_SUCCESS`
   表示已受理，逐项结果看结果缓冲。
5. SCSI 首错停止派发，等全部已发分片结算、锁外拷贝结束后，通过
   `WRITE_BATCH_RESULT.Closed[]` 回传 `{EventId, Status}`。全部 seq 已发且均成功才算成功。
   未发出任何分片的事件没有回调。强制拆盘时，未结算的事件由宿主随盘清理。
6. `AppKernel` 收到 `closed` 后调用一次 `write_event_finished`：`Status == 0` 时
   宿主提交该事件的全部 staging，负值丢弃/回滚整笔 staging；之后不再有该 `EventId`
   的分片。
7. **宿主提交线程**把 staging 记录写进媒体；`AppKernel` 不持有媒体，也没有 commit 线程。

这意味着：

- `stage_write` 成功，不代表系统写已经成立；“写成功”表示记录已进 staging，不表示已落盘。
- 走暂存路径的 fragment，ack 发生在写进媒体之前；宿主自己的提交线程负责最终落盘。
- `write_event_finished` 成功到来前，宿主必须保留 staged 记录。
- 写事件终态只由驱动的 `closed` 给出，宿主不得按自己收到的 seq 推断成败；分片被 ack
  意味着 `stage_write` 已经返回，`closed` 一定排在所有已发分片的 `stage_write` 之后。
- `write_event_finished` 成功表示“这个写请求的所有 seq 都已被接收/ack”，同样
  不表示媒体已落盘；宿主收到成功后再安排写回媒体。
- 失败终态是整笔的：宿主丢弃该 `EventId` 的全部 staging，不保留已成功的 seq。
- 走直写路径的 fragment 在 ack 结算时已经进媒体，失败终态之后宿主没有可回退的暂存记录。
  这条路径只管吞吐，不提供写失败回退。
- 非法写槽头：`EventId`/`Seq`/`DiskHandle` 仍可解析时，按 `SeqCount=1` 回一条失败
  ack，事件由驱动按失败 SRB 的 `closed` 收口；`EventId == 0` 或 `DiskHandle` 不匹配等
  无法归属的槽头把该盘置 `Broken`，由 remove/close sweep 收口。
- 磁盘移除/关闭直接释放写事件记录，不逐事件回调；宿主不能把“未收到终态”当成还会来。

当前取消模型也固定为：

- 系统取消只在 `SCSI` 处理
- `AppKernel` 不再把“某个系统请求取消”单独上浮给宿主
- 宿主只看 `write_event_finished` 做 `commit / discard`

这套模型正是为了解决“取消时全链路状态分叉”的问题。

## 11. 推荐宿主线程模型

推荐最小宿主线程模型：

- 1 个控制线程
  - 打开 session
  - 建盘删盘
  - 退出收尾
- 1 个 response 消费线程
  - 持续 `AkWaitResponse`
  - 在宿主侧做 `DiskOnline / DiskRemoved` 的 runtime 状态刷新
- 1 个 session notice 消费线程
  - 持续 `AkWaitSessionNotice`
  - 在宿主侧做 `session broken` 故障收尾

不要再在宿主层额外包一层 read/write worker pool 去和 `AppKernel` 抢职责。

数据面线程的唯一归属已经固定在 `AppKernel` 内部。

`BackendRust` 另外起了一个提交线程：`write_event_finished` 成功时把 commit 交给它执行，
避免 `AppKernel` 的写 worker 被介质写阻塞。这条线程属于宿主自己的选择，不是 SDK 要求。

## 12. 常用状态码

当前公开的常用状态码如下：

| 名称 | 值 | 典型含义 |
| --- | --- | --- |
| `AK_STATUS_SUCCESS` | `0x00000000` | 成功 |
| `AK_STATUS_TIMEOUT` | `0x00000102` | `AkWaitResponse` 超时 |
| `AK_STATUS_NO_MORE_ENTRIES` | `0x8000001A` | `AkPollResponse` 无事件 |
| `AK_STATUS_UNSUCCESSFUL` | `0xC0000001` | 泛化失败 |
| `AK_STATUS_INVALID_PARAMETER` | `0xC000000D` | 参数不合法 |
| `AK_STATUS_ACCESS_DENIED` | `0xC0000022` | 打开设备或执行操作缺权限；不当作参数错误处理 |
| `AK_STATUS_NOT_FOUND` | `0xC0000225` | 句柄未知/已 retire（close、remove 或会话 sweep 后），或目标不存在 |
| `AK_STATUS_NOT_SUPPORTED` | `0xC00000BB` | 当前协议/能力不支持；`AkOpen` 场景下通常表示版本不匹配 |
| `AK_STATUS_INSUFFICIENT_RESOURCES` | `0xC000009A` | 内存、句柄或线程资源不足 |
| `AK_STATUS_DEVICE_NOT_READY` | `0xC00000A3` | session 或 transport 未准备好 |
| `AK_STATUS_ALREADY_EXISTS` | `0xC0000035` | 驱动侧已有同句柄的盘单元 |
| `AK_STATUS_CANCELLED` | `0xC0000120` | 请求被取消或 slot 收尾取消 |
| `AK_STATUS_DEVICE_BUSY` | `0x80000011` | 拆除权在另一个调用者手里，或驱动侧单元生命周期栅栏被占用 |

`AK_STATUS_NOT_SUPPORTED` 在 `read_source` / `write_target` 里是正常返回值，表示“这次走拷贝路径”，
不是错误。

## 13. 最小接入示例

下面给出一个简化宿主骨架，只表达接线关系，不表达业务实现。示例只实现拷贝路径，
直通路径在 8.1 / 8.2 里单独说明。

```c
static AK_STATUS AK_CALL HostReadBytes(
    void* disk_ctx,
    const AK_READ_OP* op,
    void* out_buffer,
    UINT32* out_data_length)
{
    return HostReadOverlay(disk_ctx, op, out_buffer, out_data_length);
}

static void* AK_CALL HostAcquireWriteSlotBuffer(
    void* disk_ctx,
    UINT32 capacity)
{
    return HostSlotBufferPoolAcquire(disk_ctx, capacity);
}

static void AK_CALL HostReleaseWriteSlotBuffer(
    void* disk_ctx,
    void* buffer,
    UINT32 capacity)
{
    HostSlotBufferPoolRelease(disk_ctx, buffer, capacity);
}

static AK_STATUS AK_CALL HostStageWrite(
    void* disk_ctx,
    const AK_WRITE_OP* op,
    void* slot_buffer,
    UINT32 slot_capacity,
    const void* data_buffer,
    UINT32 data_length,
    void** out_replacement_buffer)
{
    return HostStageWriteFragment(
        disk_ctx,
        op,
        slot_buffer,
        slot_capacity,
        data_buffer,
        data_length,
        out_replacement_buffer);
}

static AK_EVENT_RESULT AK_CALL HostOnDiskEvent(
    void* disk_ctx,
    const AK_DISK_EVENT* event_record)
{
    HostLogDiskEvent(disk_ctx, event_record);

    switch (event_record->Type) {
    case AkDiskEventStopRequest:
        /* 只做可逆准备，返回本次决定。 */
        return HostPrepareStop(disk_ctx, event_record->Flags);

    case AkDiskEventStopResult:
        /* 对照原决定处理提交结果，不在这里释放介质。 */
        HostFinishStopAttempt(disk_ctx, event_record->Flags, event_record->Status);
        return AkEventHandled;

    case AkDiskEventDeviceRemoved:
        /* 句柄的最后一次使用：取走 staging、释放宿主侧资源。
           没有 ack，回调返回后 AppKernel 直接拆除。 */
        HostReleaseDiskResources(disk_ctx);
        return AkEventHandled;

    default:
        return AkEventNotHandled;
    }
}

void RunHost(void)
{
    AK_OPEN_PARAMS open_params = {0};
    AK_DISK_PARAMS disk_params = {0};
    AK_DISK_OPS disk_ops = {0};
    AK_SESSION_HANDLE session = 0;
    AK_DISK_HANDLE disk = 0;

    open_params.InitialResponseQueueCapacity = 64;
    open_params.InitialSessionNoticeQueueCapacity = 64;
    open_params.LogFn = HostLog;
    open_params.LogCtx = NULL;

    if (AkOpen(&open_params, &session) != AK_STATUS_SUCCESS) {
        return;
    }

    StartEventThread(session);

    disk_ops.read_bytes = HostReadBytes;
    disk_ops.acquire_write_slot_buffer = HostAcquireWriteSlotBuffer;
    disk_ops.release_write_slot_buffer = HostReleaseWriteSlotBuffer;
    disk_ops.stage_write = HostStageWrite;
    disk_ops.on_event = HostOnDiskEvent;

    disk_params.ClientToken = 1;
    disk_params.SectorSize = 512;
    disk_params.DiskSizeBytes = 64ull * 1024ull * 1024ull;
    disk_params.QueueDepth = 96;
    disk_params.WriteSlotBytes = 1024u * 1024u;
    disk_params.ReadWorkerCount = 4;
    disk_params.WriteWorkerCount = 4;
    disk_params.AckBatchMaxRanges = 96;
    disk_params.ReadOnly = 0;
    disk_params.PageDelivery = 0;
    disk_params.MediaSection = 0;

    if (AkCreateDisk(session, &disk_params, &disk_ops, host_disk_ctx, &disk) != AK_STATUS_SUCCESS) {
        AkClose(session);
        return;
    }

    WaitForStopSignal();

    AkRemoveDisk(disk);
    AkClose(session);
}
```

response 线程最小处理模型：

```c
for (;;) {
    AK_RESPONSE response_record = {0};
    AK_STATUS status = AkWaitResponse(session, 1000, &response_record);

    if (status == AK_STATUS_TIMEOUT) {
        continue;
    }
    if (status != AK_STATUS_SUCCESS) {
        break;
    }

    switch (response_record.Type) {
    case AkResponseDiskOnline:
        HostMarkDiskOnline(response_record.ClientToken);
        break;

    default:
        break;
    }
}
```

session notice 线程最小处理模型：

```c
for (;;) {
    AK_SESSION_NOTICE notice_record = {0};
    AK_STATUS status = AkWaitSessionNotice(session, 1000, &notice_record);

    if (status == AK_STATUS_TIMEOUT) {
        continue;
    }
    if (status != AK_STATUS_SUCCESS) {
        break;
    }

    if (notice_record.Type == AkSessionNoticeBroken) {
        HostStop();
        break;
    }
}
```

## 14. 宿主接入检查清单

- 是否先完成驱动安装/修复，再调用 `AkOpen`？
- 是否只用一个线程直接消费 `AkWaitResponse / AkPollResponse`？
- 是否实现了 overlay 读视图，而不是只读介质？
- 是否提供了 `acquire_write_slot_buffer` / `release_write_slot_buffer`，并且容量按传入的 `capacity` 分配？
- 是否把 write 先写到暂存层，而不是直接落到介质（除非自己开了 `write_target`）？
- 是否由宿主自己的提交线程把 staging 记录写回媒体？`write_event_finished` 成功只表示全部 seq 已 ack 且系统写请求成功，不表示已落盘。
- 是否实现 `write_event_finished`：成功提交该 `EventId` 的 staging，失败/取消丢弃？
- 提供 `read_source` 时是否同时实现了 `release_read_sources`，并在租约期间不覆盖那段媒体内存？
- 提供 `write_target` 时是否同时实现了 `release_write_targets`，并在占用期间拒绝同段读租约？
- 页交付盘是否 `PageDelivery=1` 且 `MediaSection != 0`，并让 section 的生命周期覆盖整块盘？
- 是否在 `AkSessionNoticeBroken` 时停止等待“补齐所有最终事件”？
- `StopRequest` 是否只做可逆准备，`StopResult` 是否按原决定和提交状态结算，失败时撤销准备并保持正常 I/O？
- `AkDiskEventDeviceRemoved` 回调是否当作句柄的最后一次使用，并完成 staging 接管与宿主资源释放？
- 是否保证 `disk_ctx` 在 `AkRemoveDisk / AkClose` 返回前一直有效？
- 是否避免在宿主回调里反向阻塞 `AppKernel` 控制 API？
- 是否避免把系统设备路径枚举作为建盘成功判据？
