# BackendRust 模型

本文只讲 BackendRust 的整体模型和运行逻辑，说明它负责什么、由哪些对象协作、数据怎样流动、各种“盘要没了”的情况怎样处理。具体接口、参数、错误码和实现细节看 [BackendRust SDK 文档](../../../windows/BackendRust/BackendRust-SDK文档.md)。

驱动和 AppKernel 冻结在 0.1.2.3：系统侧只负责把磁盘读写和系统事件交给用户态，不再替用户态保管“还没写进介质”的写数据。BackendRust 住在用户态，是暂存字节与盘生命周期的唯一负责人；应用层 `Media` 负责单盘资源及其写回/释放。

## 1. 它负责什么

BackendRust 把 AppKernel 的 C 接口包装成安全的 Rust 对象，并承担写数据暂存：

1. 把系统发来的通知整理成上层可消费的事件；
2. 保管系统已确认、尚未写进介质的写数据，按裁决提交或丢弃；
3. 在系统弹出、应用删除、系统冷拔、关闭会话时协调拆除，按 `Adopt` 或 `Discard` 收尾并通知回调。

它不负责系统盘路径、文件系统、UI，也不定义具体介质。对 BackendRust 来说，介质只有两种互斥访问方式：标准 ByteIO 的 `read_at`/`write_at`，或 Windows Section 句柄。缓存、压缩、网络、文件、内存等细节由应用层 `Media` 实现；`BackendRust` 只通过 `DiskCallbacks` 取得生命周期与可选性能信息。

## 2. 对外对象

- **会话**：一次打开到关闭的运行时。上层通过会话建盘、取事件、关会话，并读取只读诊断视图。会话关闭后不能重用。
- **磁盘**：一块盘本身。`Disk` 是盘身份，克隆指向同一块盘；删除、查询、通知数据变化都直接对它做。建盘完成前不出现在会话盘列表中，内部拆除在创建完成前返回 `DiskCreating`。
- **访问能力 `DiskAccess`**：`Slot(Arc<dyn ByteIo>)` 或 `Page(Section { handle, size_bytes })`，二选一。Slot 通过标准 ByteIO 四操作访问；Page 把 Section 句柄交给驱动，微端口直接服务 I/O。
- **生命周期回调 `DiskCallbacks`**：与访问能力分开，提供 `cache_busy`、`discard_pending`、`adopt_pending`、`adopted_count`、`flush_page`，以及仅 Slot 使用的可选 `source_ptr` / `target_ptr` 直通地址。
- **事件**：只有四类，`SessionBroken`、`StopRequest`、`StopResult`、`DeviceRemoved`。`DiskOnline` / `DiskRemoved` 应答只累计诊断计数，逐笔写成败直接驱动暂存提交或丢弃。

应用层 `Media`（`windows/host-media`）组合 `ByteIo + DiskCallbacks`，并决定使用 Page 还是 Slot；`attach_media` 把二者拆开交给 `Session::create_disk`。`BackendRust` 不依赖 `Media` 类型。

## 3. 一条主线

**开会话**：打开 AppKernel 会话，启动一条通知线程轮询应答与通知。

**建盘**：应用交出 `DiskAccess` 与 `Arc<dyn DiskCallbacks>`。BackendRust 校验参数和容量、分配 `device_id`、先在会话盘表建立对象，再调用 `AkCreateDisk`。建盘成功前会话不列出该盘；建盘失败时对象移除并释放本地状态，但访问能力与回调仍归应用所有，应用自行回收或重试。建盘期间抢先到达的事件不会丢失。

**正常读写**：

- Slot 读：通过 ByteIO `read_at` 读介质，在盘锁内按接受顺序叠加尚未落盘的暂存数据。
- Slot 写：能给出直通写地址且无冲突时由驱动直接写介质；否则 `stage_write` 接管整块写数据，等系统确认成功或失败；成功按顺序 `write_at` 提交，失败整笔丢弃。
- Page 盘：驱动通过 Section 服务 I/O，BackendRust 不投数据面批、不调用 ByteIO 读写，只接收事件并在需要时用 `flush_page` 确认映射刷写与文件同步。
- 暂存快满时进入背压态，暂停发放新租约，等已有直写租约归还并提交腾出空间，再恢复；不把写失败或重试推给系统。

**系统弹出**：系统先问能否停止。BackendRust 在 `StopRequest` 同步把盘置为 `Prepared`，拒绝新写/暂存，返回可接受；上层不自行写回。系统给出 `StopResult` 后：成功且存在暂存时，提交线程调用 `DiskCallbacks::adopt_pending` 接管写回；失败时按正常写路径写回暂存；没有暂存时当场完成状态迁移，Page 盘成功时先 `flush_page`。系统不保证随后一定发 `DeviceRemoved`，因此成功后的写回在裁决阶段完成。

**应用删除**：`Disk::remove(policy)` 停止新准入、等待在途访问归零，再把剩余暂存按 `Adopt`（`adopt_pending`/`flush_page` 写回并同步）或 `Discard`（`discard_pending` 丢弃）处理。失败保留记录，可重试；成功返回 `Ok(true)`，访问资源仍由应用持有。

**系统冷拔**：`DeviceRemoved` 使 AK 绑定失效并投递事件，应用随后调用 `remove(policy)` 回收；不需要再向系统发删除命令。

**关会话**：不再接新盘，停通知线程，逐盘按 `Discard` 收尾并 join 提交线程，调用 `AkClose`。`Drop` 是进程退出路径，不调用 `AkClose`，保留指针可达对象并泄漏会话图，由进程终止回收。

## 4. 数据什么时候归谁

- 未落盘写数据只归 BackendRust 暂存一份。系统定局前读能看到它；失败或丢弃后消失。
- 访问资源与应用层 `Media` 从建盘前到拆除后一直归应用所有。BackendRust 不取得所有权、不在 `remove` 时返回它；应用必须保持 ByteIO、回调地址、Page 映射有效直到 `remove` 返回，并在接管写回/缓存排空完成或显式丢弃后才释放。
- 盘的身份是 `Disk` 对象本身，不是会被复用的 `device_id`。
- 会话、盘、回调、媒体各有唯一生命周期负责人；BackendRust 只持有内部对象和回调 `Arc` 的引用。

## 5. 为什么事件只有四类

上层只需要知道“出事了要做什么”：会话失效、系统请求停止、停止有结果、设备被移除。普通应答和逐笔写结果不进入事件流；写结果直接驱动暂存提交或丢弃，停止写回完成后才投递 `StopResult`。

## 6. 固定纪律

- 介质读写不在盘锁内执行，锁只保护状态。
- 等待有确定结束原因，不靠超时假装完成。
- 错误类型化；`BackendError` 只用于回调边界。
- 同一时间只允许一个上层消费者取会话事件。
- 每次提交、写回、删除、关闭走同一套流程。
- 关闭会话固定按丢弃暂存收尾；要保留数据，上层先逐盘 `remove(RemovePolicy::Adopt)`。
- 提交线程每盘按需创建，不跨盘共享。

## 7. 已知取舍

- `Drop` 不调用 `AkClose`，有意保留 AppKernel 仍可能访问的对象，受控退出必须显式 `Session::close()`。
- 系统冷拔后由上层调用 `remove` 回收；BackendRust 不在回调内直接释放访问资源。
- 旧公开面一次删干净，不保留 `Media` 类型或兼容层。
