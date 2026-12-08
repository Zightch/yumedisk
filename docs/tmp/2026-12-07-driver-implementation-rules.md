# 驱动重写实现约定

给新实现代理的硬约束。**先读[协议契约](./2026-12-07-driver-protocol-contract.md)和
[主干文档](./2026-12-06-driver-mainline.md)，再动手。**

## 0. 范围与禁止

- 只写 `windows/YumeDiskKMDF/**` 与 `windows/YumeDiskSCSI/**`。
- **不改** `windows/shared/*.h`（协议冻结）、不改 `windows/AppKernel/**`、不改 `BackendRust`。
- 不新增命令号、不新增 IOCTL、不新增协议字段。
- **不要读** `C:\Users\Zightch\Desktop\driver-back` 里的 `.c` / `.h`（那是旧实现）。构建模板
  （`.sln`、`.vcxproj`、`.inf`）可以照抄，那是打包与签名管线，不是逻辑。
- 不要读 AppKernel 的实现。

## 1. 锁：只有这几种，多一种都不行

**允许新增的锁：**

| 锁 | 位置 | 保护什么 | IRQL |
| --- | --- | --- | --- |
| `TargetLock`（每 target 一把 `KSPIN_LOCK`） | 状态表 | 生命周期、代次、在飞计数 | 任意 |
| `AdapterLock`（每 adapter 一把） | 控制器 | 控制器队列 / 待处理位 | 任意 |
| `SessionLock`（每会话一把） | 会话状态表 | 会话生命周期、端点代次 | 任意 |

**禁止新增：**

- 任何 `WDFWAITLOCK` / `KEVENT` 型互斥，用来保护"某个动作正在进行"；
- 任何"跨模块互斥"的锁（例如媒体侧和生命周期侧共用一把，为了协调顺序）；
- 任何在持锁期间可能等待的锁；
- 任何保护"某个资源是否可用"的锁——那是状态表的职责。

**锁顺序（唯一允许的嵌套）：**

```text
TargetLock → （无）
AdapterLock → （无）
SessionLock → （无）
```

三把锁之间**不允许嵌套**。需要跨对象一致性时，先取一次快照、放锁、再各自处理。

**自旋锁内禁止：**

- 调用 PASSIVE-only 的 API（`MmProbeAndLockPages`、`MmGetSystemAddressForMdlSafe`、
  `MmMapViewInSystemSpace`、文件 I/O、`KeWaitForSingleObject` 带 `NULL` 或非零超时）；
- 任何批量数据拷贝（> 一个结构体）。**1 MiB 的介质拷贝必须在 PASSIVE 做，不能在锁内。**
- 任何 `ExAllocatePool*`。

## 2. 分支：哪些必须写、哪些现在不能写

**必须写的（少一条就是缺陷）：**

1. 入口校验：payload 长度、`Header.Size`、`Header.TargetId` 与 payload 的 `TargetId` 一致、
   命令与 Header 组合合法。
2. 分配失败：返回错误，**不得留下任何已改状态**。
3. SRB 状态映射与 sense code（见契约 §7）。
4. cancel / reset / abort 语义（契约 §7）。
5. 产品语义分支：弹出的两种回答、移除的两个来源、关闭的两条入口、只读盘拒写。
6. 非法 target / 非法会话的确定拒绝。

**现在不能写的（写了就是返工）：**

- 超时兜底（"等不到就按失败完成"）；例外只有契约里写明的三处宿主预算（flush、弹出排空、接管 ack）。
- 内部重试、重发、退避循环。
- 去重标志、三态完成认领、`Signature`/`Completed` 这类"防重复回调"的机制。
- "怕回调不来"的延迟事件或补发。
- 为兼容旧行为保留的第二条路径（例如同一件事两个入口、两套拆除）。
- 任何"先做一半、失败再回滚"的写法。§12 的原子受理要求在受理前把资源要齐。

## 3. 等待：只允许两类

| 允许 | 说明 |
| --- | --- |
| 等自己创建的对象 | 自己的 worker 退出、自己发出的动作完成 |
| 等宿主 ack | 方向反转，按契约带既有预算（flush、弹出排空、接管 ack） |

**禁止：** 等另一个模块的状态、等一把别人持有的锁、用超时"先走过去再说"。

每个等待都要在注释里写一句：**谁让它前进**。写不出来的等待，设计就是错的。

## 4. 状态与转移：唯一写者

- 每 target 一张状态表（`Lifecycle`、`Generation`、`Pending*` 计数）。
- **转移只由控制器调用**；模块只读表、发事件、收命令。
- 模块里不允许出现"如果我这个计数是零，那我就……"——那是控制器该做的判断。
- 计数用原子加减，不持表锁（快速路径）。

## 5. 内核实现要点

按契约文档「内核实现要点」那一节写。三条最容易漏：

1. **MDL 页交付**：锁页在 PASSIVE；DISPATCH 只能用 `MmGetSystemAddressForMdlSafe` 的非分页映射。
2. **section 视图**：映射在 PASSIVE；**DISPATCH 不能 unmap**，摘视图交 PASSIVE。
3. **ack 地址不 `ProbeFor*`**：`KernelVa` 是 KMDF 系统映射，`PayloadVa`/`SourceVa`/`MediaVa`
   是提交进程用户地址；只在结算线程、PASSIVE 解引用，`__try` 收口。

## 5.1 缓冲与 ack 指针（联网核实后的定稿）

### METHOD_OUT_DIRECT 的方向

`IOCTL_YUMEDISK_APP_COMMAND` 用 `METHOD_OUT_DIRECT`：

- **输入是 buffered**（I/O manager 复制到 `SystemBuffer`）；
- **输出是 direct**（I/O manager 为输出缓冲建 MDL、锁页）。

依据：`buffer-descriptions-for-i-o-control-codes` 原文 “METHOD_OUT_DIRECT is specified if the driver …
writes data into the buffer … The MDL describes an output buffer”。

### 输出缓冲地址的有效范围

`WdfRequestRetrieveOutputBuffer` 返回的是"该缓冲的地址"，KMDF 文档没有把它写成"用户地址或系统地址"的结论。
因此只允许一条保守规则：

> **输出缓冲地址只保证在提交这条请求的线程上下文里有效。**

需要从别的线程 / worker / DPC 碰它，必须先拿 MDL 再映射：

```c
PMDL mdl = WdfRequestRetrieveOutputWdmMdl(Request, NULL);
PVOID systemVa = MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority);
```

`MmGetSystemAddressForMdlSafe` 要求 MDL 已锁页（"the specified MDL must describe physical pages that are
locked down"），返回非分页系统地址（"returns a nonpaged system-space virtual address"）。

### `KernelVa` 必须由 KMDF 填成系统映射（硬性互操作要求）

SCSI 有三类写入无法回到提交线程完成：

- 新 READ/WRITE SRB 到达（`HwStartIo`，DISPATCH、任意进程）时填读槽事件、结果头、写槽头与 payload；
- 事件记录由 flush worker 或控制器写。

所以 **`KernelVa` 与 `Slot.KernelVa` 必须是输出 MDL 的系统映射**，由 KMDF 在转发前（PASSIVE）填好：

```c
PMDL mdl = WdfRequestRetrieveOutputWdmMdl(Request, NULL);
PVOID systemVa = MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority);
```

`IOCTL_YUMEDISK_APP_COMMAND` 的输出是 direct，MDL 存在且页已锁；系统映射在请求完成前一直有效，DISPATCH 可用。
SCSI 侧不做任何地址转换（它拿不到提交进程上下文），只把这个值当系统地址用。

### ack 里的地址字段

`PayloadVa` / `PayloadOffset` / `SourceVa` / `MediaVa` 由应用填，指向它自己的缓冲：

- **没有 MDL、不锁页、驱动不探测**；
- 只在**结算这条 ack 的那个线程**（应用的 ioctl 调用线程）、PASSIVE 解引用；
- 非法地址用 `__try` 收口成 `STATUS_INVALID_USER_BUFFER`；
- **不得 `ProbeFor*`**：`2c7822f1` 加过，结果所有读写 ack 被判非法。

### 为什么现在没出问题

旧实现的这些解引用全部发生在**应用自己的 ioctl 线程**里：当前进程就是这块地址的所有者，缺页能换入、
非法地址会被 `__try` 接住。

这是一条**隐式不变量，不是保证**。一旦有人把解引用挪到 worker / DPC / 另一个进程上下文，同一个数值就按
那个进程的地址空间解释——可能指向别的进程内存（静默写坏），也可能非法（蓝屏）。

### 新实现的硬规则

1. 任何用户地址（ack 字段、直连端点缓冲）只在**提交者线程、PASSIVE** 解引用。
2. 需要延迟处理的路径（例如事件槽延迟交付）必须先解决"在谁的上下文里写"：
   要么回到提交者线程写，要么由 KMDF 先映射成系统地址再传下来。**不许绕过。**
3. 没有任何内核 API 能把"别的进程的用户 VA"变成系统映射，除非在那个进程里
   `IoAllocateMdl + MmProbeAndLockPages`（或 `KeStackAttachProcess`）。所以"先转映射再用"这条路不存在。

## 6. 交付

- 先给一个**能编译、能装、能建会话**的骨架，再往里填逻辑；每一步都能编译。
- 每个工程 Debug + Release 都要 `/W4 /WX` 0 警告 0 错误。
- 构建时带 `-p:YumeDriverInfRevision=<n>`（每个代理用不同的 n，例如 KMDF 用 201、SCSI 用 202），
  否则驱动库不会更新。
- **不要改** `windows/shared/YumeDriverSelfSign.targets` 的规则，只用它提供的能力。
- 报告里写清：实现了哪些命令、哪些路径、哪些契约条目对应哪段代码；以及所有你**没有**实现的
  分支和原因。
