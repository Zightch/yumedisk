# BackendRust SDK 文档

本文档面向 `BackendRust`（crate `backend_rust`）的宿主接入方，描述当前公开面、访问能力、回调、事件、诊断字段和调用流程。模型说明见 [`docs/projects/backendrust/model.md`](../../docs/projects/backendrust/model.md)，应用层 `Media` 定义在 [`windows/host-media/src/media.rs`](../host-media/src/media.rs)，ByteIO 契约见 [`byteio/SPEC.md`](../../byteio/SPEC.md)。

## 1. 定位

`BackendRust` 是冻结的 `AppKernel 0.1.2.3` C ABI 的安全 Rust 封装层。它把磁盘读写、系统事件和写入暂存接入 Rust，同时不定义应用层 `Media` 类型：

- 公开对象是 `Session`、`Disk`、`Event`，访问与生命周期边界是 `DiskAccess`、`Section`、`DiskCallbacks`。
- 建盘时接收互斥的访问能力：`DiskAccess::Slot(Arc<dyn ByteIo>)` 或 `DiskAccess::Page(Section)`，以及独立的 `Arc<dyn DiskCallbacks>`。
- 自身只通过暂存保管“系统已确认、但尚未写进介质”的写数据，并按系统裁决提交或丢弃。
- 不负责系统可见盘路径枚举、具体介质实现、UI、文件系统组织。
- 不引入 async runtime；线程由同步线程、互斥锁和条件变量推进。

`Media: ByteIo + DiskCallbacks` 是应用层组合接口（定义在 `windows/host-media`）；宿主通过 `host_media::attach_media(media)` 得到 `DiskAccess` 与回调并传入 `Session::create_disk`。`BackendRust` 不依赖任何应用层 Media 类型。

## 2. 公开面总览

crate 根导出：

- 核心对象：`Session`、`Disk`、`Event`
- 访问与回调：`DiskAccess`、`Section`、`DiskCallbacks`
- 配置与策略：`SessionConfig`、`DiskParams`、`RemovePolicy`
- 快照与统计：`SessionSnapshot`、`SessionStats`、`DiskSnapshot`、`DiskWaitSnapshot`、`BackendDiagnosticSnapshot`、`ComponentVersionSnapshot`、`CloseReport`、`BackendDiagnosticHandle`
- 无会话查询：`query_component_version_snapshot()`，返回驱动版本与最大盘数；失败返回默认值（`max_disk_count = 0`）
- 错误：`SessionError`、`CreateDiskError`、`CreateDiskErrorKind`、`BackendError`、`RemoveError`、`NotifyError`
- 常量：`SECTOR_ALIGNMENT_BYTES`、`DEFAULT_SECTOR_SIZE`、`DEFAULT_QUEUE_DEPTH`、`DEFAULT_WRITE_SLOT_BYTES`、`DEFAULT_READ_WORKER_COUNT`、`DEFAULT_WRITE_WORKER_COUNT`、`DEFAULT_ACK_BATCH_MAX_RANGES`、`DEFAULT_FRIENDLY_NAME`、`DEFAULT_INITIAL_RESPONSE_QUEUE_CAPACITY`、`DEFAULT_INITIAL_SESSION_NOTICE_QUEUE_CAPACITY`、`FRIENDLY_NAME_MAX_CODE_UNITS`、`MAX_ACK_BATCH_MAX_RANGES`、`MAX_LOG_LINES`、`MAX_SLOT_BUFFERS`、`STAGING_BACKLOG_MIN`、`STAGING_BACKLOG_MAX`、`STAGING_BACKLOG_QUEUE_FACTOR`

## 3. `Session`

`Session` 内部持有 `Arc<SessionInner>`，实现 `Send + Sync`，所有方法取 `&self`。会话是一次性对象：关闭后所有入口按关闭处理，不能重新打开。

```rust
impl Session {
    pub fn open(config: SessionConfig) -> Result<Session, SessionError>;
    pub fn create_disk(
        &self,
        params: DiskParams,
        access: DiskAccess,
        callbacks: Arc<dyn DiskCallbacks>,
    ) -> Result<Disk, CreateDiskError>;
    pub fn disks(&self) -> Vec<Disk>;
    pub fn next_event(&self, timeout: Option<Duration>) -> Option<Event>;
    pub fn close(&self) -> CloseReport;
    pub fn snapshot(&self) -> SessionSnapshot;
    pub fn stats(&self) -> SessionStats;
    pub fn session_state_text(&self) -> String;
    pub fn component_version_snapshot(&self) -> ComponentVersionSnapshot;
    pub fn log_lines(&self) -> Vec<String>;
    pub fn diagnostic_handle(&self) -> BackendDiagnosticHandle;
}
```

### 3.1 `Session::open`

1. 校验 `SessionConfig`，非法返回 `SessionError::InvalidConfig`。
2. 调用 `AkOpen`，失败返回 `SessionError::AppKernel(status)`，保留原始 `AK_STATUS`。
3. 启动每会话一条通知线程，轮流调用 `AkPollResponse` 和 `AkPollSessionNotice`；启动失败时关闭已打开的 AK 会话，返回 `SessionError::Win32(code)`。

### 3.2 `create_disk`

- 入口校验 `DiskParams` 与 `access.size_bytes()`；`DiskAccess::Page` 的 `Section.handle == 0` 返回 `InvalidConfig`。
- 校验通过后先创建盘对象并加入会话盘表，再调用 `AkCreateDisk`，因此建盘 `Starting` 窗口内到达的 `StopRequest` / `DeviceRemoved` 不会丢失。
- 失败时从会话盘表移除对象并返回 `CreateDiskError { kind }`。应用仍持有传入的 `ByteIo` / Section / 回调资源；`BackendRust` 不携带或返回应用 Media。
- `params.device_id` 为 `None` 时从 `1` 开始寻找最小空闲编号；显式值允许 `0` 和大于 `254` 的值。
- 建盘完成前该盘只存在于会话内部盘表，`Session::disks()`、`Session::snapshot()` 不列出建盘中的盘；建盘成功后进入 `Running`。若创建期间已冷拔，则进入 `Detached`，不再发布已失效的句柄。对尚未完成建盘的内部盘调用拆除返回 `RemoveError::DiskCreating`。
- 建盘和关闭共用同一把互斥锁串行：建盘进行中时 `close()` 等待建盘结束；关闭中或关闭后的建盘返回 `CreateDiskErrorKind::SessionClosing`。会话已失效（Broken）时建盘返回 `CreateDiskErrorKind::AppKernel(AK_STATUS_DEVICE_NOT_READY)`。

### 3.3 `next_event`

- 单消费者阻塞等待；`timeout == None` 一直等，`Some(d)` 超时返回 `None`。
- 事件队列容量取 `SessionConfig.initial_response_queue_capacity`。
- 队列满时清空队列，把会话标记为失效，并投递一条 `Event::SessionBroken { status: AK_STATUS_INSUFFICIENT_RESOURCES }`；若溢出时进入的事件本身已是 `SessionBroken`，保留它原来的 `status`。
- 会话关闭或已失效且队列为空时，`next_event` 返回 `None`。
- 会话关闭、失效或事件到达会唤醒等待者。

### 3.4 `close`

`close()` 幂等，只有一个调用者推进清理，其余调用者等待到清理完成后返回同一份 `CloseReport`；关闭者中途 panic 会释放串行锁，后续调用返回默认报告，避免重复调用 AK。正常关闭顺序：

1. 在事件队列锁内将会话置为 Closing，唤醒事件和磁盘等待者。
2. 唤醒并 join 通知线程。
3. 逐盘等待已入队提交完成并 join 提交线程，按 `RemovePolicy::Discard` 拆除该盘（`teardown` 内部等待介质空闲并调用回调收尾）。
4. 调用 `AkClose`，对逐盘删除失败的对象执行本地清理。
5. 清空盘表和事件队列，置会话为 Closed。

`CloseReport` 字段：`disks_released`（本次关闭中通过逐盘拆除交回介质的盘数）。

`Drop for Session` 走进程退出路径：置 Closing、停通知线程、join 提交线程、丢弃暂存并调用 `DiskCallbacks::discard_pending`，**不调用 `AkClose`、`AkRemoveDisk`**。此时 `AppKernel` 的会话和盘句柄仍然存在，事件线程与日志回调仍可能访问 `disk_ctx`（`DiskInner`）和 `LogCtx`。因此 `Drop` 保留盘表并有意泄漏 `SessionInner`（`Arc`），不释放 `DiskInner`、访问资源或日志缓冲，由进程终止回收。受控关闭显式调用 `close()`，返回后释放资源。

## 4. `Disk`

`Disk` 内部持有 `Arc<DiskInner>`，实现 `Clone`。盘的身份是 `Disk` 对象本身，不是 `device_id`；克隆指向同一块盘。`Drop for Disk` 不删除磁盘。

```rust
impl Disk {
    pub fn device_id(&self) -> u32;
    pub fn size_bytes(&self) -> u64;
    pub fn snapshot(&self) -> DiskSnapshot;
    pub fn notify_data_changed(&self) -> Result<(), NotifyError>;
    pub fn remove(&self, policy: RemovePolicy) -> Result<bool, RemoveError>;
}
```

- `size_bytes()` 返回建盘时从 `DiskAccess` 取得的容量；Slot 取 `ByteIo::size_bytes()`，Page 取 `Section.size_bytes`。
- `snapshot()` 返回 `DiskSnapshot`：

| 字段 | 说明 |
| --- | --- |
| `device_id` | 会话内分配的盘编号 |
| `disk_handle` | `AppKernel` 返回的 `AK_DISK_HANDLE`；建盘返回前、`DeviceRemoved` 后和拆除完成后为 `0`，`Removing` 期间可能仍保留旧句柄 |
| `disk_size_bytes` | 建盘时的容量 |
| `sector_size` | 逻辑扇区大小 |
| `read_only` | 是否对系统暴露为只读 |
| `cache_busy` | 取自 `DiskCallbacks::cache_busy()` |
| `pending_write_fragments` | 当前暂存中（`staged` 或 `committing`）的写片段数 |
| `lifecycle_text` | `creating` / `running` / `removing` / `closed` |
| `online` | 建盘完成且盘处于 `Running` 时为 `true` |

- `remove(policy)` 幂等且不消费 `self`：
  - `Ok(true)`：本次调用完成拆除；应用仍持有建盘时传入的 `ByteIo` / Section / 回调和 `Media`。
  - `Ok(false)`：盘已被本次或别的路径拆除，按成功 no-op 处理。
  - `Err(RemoveError::SessionClosing)`：会话正在关闭或已关闭。
  - `Err(RemoveError::DiskCreating)`：建盘尚未完成，本次不取得删除权、不改变盘状态。
  - `Err(RemoveError::RemoveFailed(status))`：`AkRemoveDisk` 返回非 `SUCCESS` 且非 `NOT_FOUND` 的状态（例如 `AK_STATUS_DEVICE_BUSY`），或 `Adopt` 时 `adopt_pending`/`flush_page` 失败（映射为 `AK_STATUS_UNSUCCESSFUL`）。`AkRemoveDisk` 失败时盘保持可用并可重试；回调写回失败时暂存记录放回，可再次 `remove(RemovePolicy::Adopt)` 重试。
- `remove` 统一拆除流程：
  1. 建盘未完成时返回 `DiskCreating`；否则取得删除权；其他并发 `remove` 等待并返回 `Ok(false)`。
  2. 设置盘为 Removing，拒绝新暂存和直写，作废未完成的停止准备。
  3. 非 `DeviceRemoved` 且尚未移除时调用一次 `AkRemoveDisk`；`SUCCESS` 和 `NOT_FOUND` 都按已移除处理。
  4. 关闭并 join 本盘提交线程：拆除开始后排队中的提交事件/停止接管作业不再执行，未写入的暂存记录退回 `staged`，统一交给本条目的 `Adopt` / `Discard`；正在执行的那一片介质写允许完成。
  5. 等待在途介质拷贝、读租约和直写占用归零。
  6. 取走全部暂存记录：
     - `Adopt`：Page 盘无暂存时调用 `flush_page()` 确认映射与文件同步；有暂存时调用 `adopt_pending(writes)`，Page 盘完成后继续 `flush_page()`。Slot 盘由 `adopt_pending` 负责写回及同步，默认实现返回错误（除空列表）。
     - `Discard`：Page 盘先调用 `flush_page()` 再 `discard_pending()`；Slot 盘调用 `discard_pending()` 并丢弃暂存。
  7. 从会话盘表摘除；`DiskSnapshot.disk_handle` 随拆除完成变为 `0`。
  8. `DeviceRemoved` 已使盘解绑时不再调用 `AkRemoveDisk`。
- `notify_data_changed()` 要求盘存在且处于运行态：会话关闭/已关闭返回 `SessionClosing`；建盘或非 Running 返回 `NotRunning`；盘已移除/拆除返回 `DiskGone`；其他 AK 失败返回 `AppKernel(status)`；成功返回 `Ok(())`。

## 5. `DiskAccess` 与 `DiskCallbacks`

`DiskAccess` 是互斥的访问能力选择；`DiskCallbacks` 独立提供生命周期与性能回调，二者不混在 ByteIO 契约里。

```rust
pub struct Section {
    pub handle: u64,
    pub size_bytes: u64,
}

pub enum DiskAccess {
    Slot(Arc<dyn ByteIo>),
    Page(Section),
}

pub trait DiskCallbacks: Send + Sync + 'static {
    fn source_ptr(&self, _offset: u64, _length: usize) -> Option<*const u8> { None }
    fn target_ptr(&self, _offset: u64, _length: usize) -> Option<*mut u8> { None }
    fn cache_busy(&self) -> bool { false }
    fn discard_pending(&self) {}
    fn adopt_pending(&self, writes: Vec<(u64, Vec<u8>)>) -> Result<usize, BackendError> {
        if writes.is_empty() { Ok(0) } else { Err(BackendError::InvalidParameter) }
    }
    fn adopted_count(&self) -> usize { 0 }
    fn flush_page(&self) -> Result<(), BackendError> { Ok(()) }
}
```

- `DiskAccess::Slot`：BackendRust 通过标准 `ByteIo::read_at` / `write_at`（填充由上层实现到 `write_at`）访问介质；读路径把 `read_at` 结果叠加暂存 overlay，提交线程用 `write_at` 写入。`DiskCallbacks::source_ptr`/`target_ptr` 是可选性能路径，只对 Slot 生效。
- `DiskAccess::Page`：窗口直接获得 `Section { handle, size_bytes }`，驱动通过 Section 服务 I/O；BackendRust 不调用 ByteIO 数据面回调，只注册 `on_event`。`flush_page` 用于在系统弹出成功且无暂存、`Adopt`、`Discard` 或 Page 盘的 `StopResult` 成功时确认映射刷写与文件同步；失败在 `StopResult`/`remove` 中可观察，盘与记录保留。
- `BackendError` 只作为回调错误类型导出（`InvalidParameter`、`SessionNotOpen`），不用于 `Session` / `Disk` 的错误返回。

| 回调用途 | 语义 |
| --- | --- |
| `source_ptr` | 读直通地址；`None` 或空指针表示只能通过 ByteIO 拷贝读取；存在租约、背压或暂存覆盖时 BackendRust 拒绝借出并回落拷贝 |
| `target_ptr` | 写直通地址；`None` 或空指针表示只能通过 `stage_write` 暂存；不能与读租约、读拷贝、提交或暂存覆盖同时使用 |
| `cache_busy` | 仅用于 `DiskSnapshot` 展示和宿主判断是否仍有缓存脏数据 |
| `discard_pending` | `Discard` 拆除、会话关闭或 `Session` Drop 时调用，介质应丢弃未写回数据（如网络盘接管队列） |
| `adopt_pending` | 有暂存记录的 `Adopt` 拆除或 `StopResult(0)` 时接管写回；返回错误时 BackendRust 把记录退回暂存并可重试 |
| `adopted_count` | 接管缓冲中尚未写回后端的记录数；网络盘宿主据此保持同步状态 |
| `flush_page` | 仅 Page 路径，确认 Section/映射刷写与文件同步；Slot 不调用 |

直通地址在盘生命周期内必须保持有效。读租约存在时 `write_target` 返回 `AK_STATUS_NOT_SUPPORTED`，直写占用存在时 `read_source` 返回 `AK_STATUS_NOT_SUPPORTED`；两者都与暂存覆盖区间冲突时同样回落拷贝或暂存。

## 6. 配置与校验

### 6.1 `SessionConfig`

| 字段 | 默认值 | 约束 |
| --- | --- | --- |
| `initial_response_queue_capacity` | `1024` | `> 0`；同时作为会话事件队列容量 |
| `initial_session_notice_queue_capacity` | `1024` | `> 0`；传给 `AkOpen` |

### 6.2 `DiskParams`

```rust
pub struct DiskParams {
    pub device_id: Option<u32>,
    pub sector_size: u32,
    pub queue_depth: u32,
    pub write_slot_bytes: u32,
    pub read_worker_count: u16,
    pub write_worker_count: u16,
    pub ack_batch_max_ranges: u32,
    pub read_only: bool,
    pub friendly_name: String,
}
```

| 字段 | 默认值 | 约束 |
| --- | --- | --- |
| `device_id` | `None` | `None` 从 `1` 开始找最小空闲编号；显式值不得与现有盘冲突 |
| `sector_size` | `512` | `> 0` 且按 `512` 对齐；槽路径还必须整除 `65536`（64 KiB 小槽） |
| `queue_depth` | `96` | `1..=16384` |
| `write_slot_bytes` | `1048576` | 槽路径：`>= sector_size` 且按 `sector_size` 对齐；页交付路径只要求 `> 0` |
| `read_worker_count` | `1` | `1..=256` |
| `write_worker_count` | `4` | `1..=256`；槽路径还要求 `ceil(queue_depth / write_worker_count) <= 64` |
| `ack_batch_max_ranges` | `96` | `1..=128` |
| `read_only` | `false` | 系统级只读 |
| `friendly_name` | `"Zightch YumeDisk"` | UTF-16 最多 127 个 code unit，不含 NUL；写入时补 NUL 结尾 |

容量取自访问能力：Slot 取 `ByteIo::size_bytes()`，Page 取 `Section.size_bytes`。容量为 `0` 或不能被 `sector_size` 整除时返回 `CreateDiskErrorKind::MediaSizeMismatch`；其他参数非法返回 `CreateDiskErrorKind::InvalidConfig`。

`queue_depth` 同时决定暂存背压阈值：`limit = clamp(queue_depth × 4, 64, 256)`。暂存片段数达到 `limit` 进入背压态，降到 `limit / 2` 才退出；背压态会暂停发放新的直写/读源地址租约，需要让当前 AK 批次继续推进时允许暂存暂时超过 `limit`，详见 §8.4。

## 7. 事件 `Event`

```rust
pub enum Event {
    SessionBroken { status: i32 },
    StopRequest { disk: Disk, attempt: u32 },
    StopResult { disk: Disk, attempt: u32, status: i32 },
    DeviceRemoved { disk: Disk },
}
```

- `SessionBroken`：收到 `AkSessionNoticeBroken`、通知线程轮询返回非 `AK_STATUS_NOT_FOUND` 的错误、惰性提交线程启动失败，或事件队列溢出时投递；会话标记失效。
- `StopRequest`：`on_event(StopRequest)` 被接受（返回 `Handled`，盘已进入 `Prepared`）后投递；`attempt` 取自事件 `Flags`。被拒绝（`NotHandled` / `Failed`）时不投递。
- `StopResult`：同一 `attempt` 的 `StopResult` 完成写回或回滚（或没有暂存记录、直接完成状态迁移）后投递；`status` 为原始 `AK_STATUS`。`attempt` 不匹配的结果被忽略，不投递事件。
- `DeviceRemoved`：`on_event(DeviceRemoved)` 使盘的 AK 绑定失效并投递事件。正在建盘或删除的调用仍负责完成本次操作。

`AkResponse`（`DiskOnline` / `DiskRemoved`）不进事件流，只累计诊断中的 `responses_observed`；`write_event_finished` 也不进事件流，它直接驱动整事件提交或丢弃。

## 8. 运行行为

### 8.1 线程

- 每会话一条通知线程：`AkPollResponse` / `AkPollSessionNotice`；响应只更新诊断统计；`Broken` 通知投递 `SessionBroken` 并标记会话失效；轮询返回 `NOT_FOUND` 时线程干净退出，返回其他错误时把会话标记失效、投递 `SessionBroken { status }` 并退出。空闲时通过 `park_timeout` 等待最多 50 ms，`close()` 和 `Drop` 通过 `unpark` 唤醒。
- 每盘至多一条提交线程，惰性创建：
  - 第一次有成功终态、需要写进介质的暂存记录时创建；
  - 第一次收到匹配、且仍有暂存记录要写回/接管的 `StopResult` 时创建；
  - 无暂存记录的 `StopResult` 直接在回调线程完成状态迁移，不创建线程、不调用介质；Page 盘在此调用 `flush_page`。
  - 纯直写盘、页交付盘在没有数据面暂存且没有带暂存的 `StopResult` 时不创建。
- 删除和关闭都 join 本盘提交线程；关闭时提交线程先处理完已入队任务再退出；`remove` 进入拆除后排队中的提交/停止接管作业不再执行（退回 `staged` 交给拆除策略），已开始的介质写允许完成。
- 不引入 async runtime。

### 8.2 `AK_DISK_OPS` 回调

槽路径注册全部回调；页交付盘（`DiskAccess::Page`）只注册 `on_event`，其余为空，并向 `AkDiskParams` 填 `PageDelivery = 1` 与 `MediaSection`。

| 回调 | 行为 |
| --- | --- |
| `read_bytes` | 锁外通过 ByteIO `read_at` 读介质，在盘锁内按接受顺序叠加暂存数据。直写占用期间等待。无直写目标的盘正在提交普通片段时，新读与该片段不重叠即可并行，重叠时等待。 |
| `read_source` | 非空、无背压、无直写或提交冲突、无暂存覆盖时通过 `DiskCallbacks::source_ptr` 借出读地址。 |
| `release_read_sources` | 归还读源租约并唤醒等待者。 |
| `write_target` | 盘允许写入、长度非零、无背压、无读源、读拷贝、提交及暂存覆盖冲突时通过 `DiskCallbacks::target_ptr` 登记直写租约。 |
| `release_write_targets` | 同一写线程按批次归还直写租约并唤醒等待者。 |
| `acquire_write_slot_buffer` | 从每盘槽缓冲池按容量取块；无匹配则分配；最多缓存 64 块 |
| `release_write_slot_buffer` | 按容量归还槽缓冲；池满则释放 |
| `stage_write` | 校验载荷范围、序号和同事件分片一致性。通过准入后接管原槽并按接受顺序编号。替换缓冲区保持为空，失败时原槽归 AK 回收。 |
| `write_event_finished` | 盘可提交时 `SUCCESS` 整事件转 `committing` 并交给提交线程；非 `SUCCESS` 整事件丢弃 |
| `on_event` | 同盘串行、跨盘并发：`StopRequest` 同步准备；`StopResult` 有暂存时校验并入提交队列、无暂存时当场完成状态迁移；`DeviceRemoved` 标记移除 |

直写能力在盘创建时通过 `DiskCallbacks::target_ptr(0, 1)` 探测。回调参数非法返回 `AK_STATUS_INVALID_PARAMETER`；`stage_write` / `write_target` 在盘已关闭、移除、`Prepared` 或会话关闭/失效时返回 `AK_STATUS_CANCELLED`，`read_bytes` 在盘已关闭或移除时返回 `AK_STATUS_CANCELLED`；介质读写失败映射为 AK 状态：`INVALID_ARGUMENT`/`OUT_OF_RANGE` → `AK_STATUS_INVALID_PARAMETER`，`READ_ONLY` → `AK_STATUS_ACCESS_DENIED`，`UNSUPPORTED` → `AK_STATUS_NOT_SUPPORTED`，其他 → `AK_STATUS_UNSUCCESSFUL`。

### 8.3 暂存状态与读视图

暂存集合仅保存待定和正在提交的记录。提交成功、丢弃、拒绝或接管完成后直接移除记录。

- 同一写事件内 `TotalSeq` 必须一致；重复 `Seq` 返回 `AK_STATUS_INVALID_PARAMETER`。
- `pending_write_fragments` 只统计尚未到终态（`staged`、`committing`）的片段。
- 读视图按接受序叠加所有 `staged` 和 `committing` 片段。
- 同一写事件内按接受序写入介质。
- 提交失败时把该事件尚未提交的片段放回 `staged`。
- 提交线程在 `Draining` 阶段停止借出新地址，等待旧租约归还。仍有读源租约时允许拷贝读完成同批剩余槽，最后一个读源归还后停止新拷贝。直写能力介质还需等已开始的拷贝完成。普通介质允许已开始的拷贝与提交并行。
- `Writing` 记录当前提交片段的半开区间，允许无直写目标的盘并行处理不重叠的新读拷贝。支持直写目标的盘提交时及停止接管期间使用 `Exclusive`，阻止新读拷贝。两者都不发放新租约。介质操作在锁外执行，结束后恢复 `Idle` 并唤醒等待者。
- 惰性启动提交线程失败时保留暂存并报告 `SessionBroken`，避免从 AK 回调跨 FFI 展开异常。

### 8.4 背压态（暂存满）

暂存片段数 `pending_fragments` 达到 `limit = clamp(queue_depth × 4, 64, 256)` 时进入背压态；降到低水位 `limit / 2` 时退出，由 BackendRust 内部管理，不依赖驱动超时或重试。

- 背压态暂停发放新的裸指针租约：`write_target` 与 `read_source` 返回 `NOT_SUPPORTED`（`write_target` 失败后驱动回落 `stage_write`；`read_source` 失败后回落 `read_bytes` 拷贝）。
- AK 写线程先处理新槽，再交付同一批中的 `Closed[]`。如果没有可独立推进的提交，允许继续收槽，让当前事件取得其余分片和终态。
- AK 写线程持有直写租约时也可以继续收槽，直到它能重投 ACK 并归还租约。其他线程不能借用这份租约绕过等待。
- 有可提交记录且当前线程没有直写租约时，等待提交腾出空间。每次唤醒重新检查盘状态、提交资格与水位。
- `limit` 是背压水位，无法单独推导暂存内存峰值。超限期间仍按实际片段数报告 `pending_write_fragments`。达到低水位后重新允许借出地址。背压本身不向系统返回写错误，也不依赖定时重试。

### 8.5 停止

- `StopRequest(attempt)`：
  - 盘处于 `Creating` 或 `Running` 时同步进入 `Prepared { attempt }`，当场完成、不写介质，拒绝新暂存和直写，返回 `Handled`；
  - 新 `attempt` 在 `Prepared` 期间到达时替换旧准备并重新准备；
  - 盘已解绑或正在拆除时返回 `NotHandled`；会话关闭/失效返回 `Failed`；均保留盘与句柄。
- `StopResult(attempt, status)`：
  - `attempt` 不匹配或盘不存在未完成准备时忽略；
  - 有暂存时 `on_event` 校验后把 `CommitJob::StopResult` 放入本盘提交队列，立即返回 `Handled`，不等待写回；
  - 提交线程执行写回：`status == 0` 走 `DiskCallbacks::adopt_pending`；`status != 0` 按正常 Slot 写路径调用 `ByteIo::write_at` 写回暂存（Page 盘没有 ByteIo 写路径，写失败时保留记录）；失败时把未提交记录放回 `staged`；
  - 写回完成后在盘锁内检查同一 `attempt` 与生命周期，把 `Prepared { attempt }` 置回 `Live`，再投递 `Event::StopResult`；
  - 没有暂存记录的裁决不创建提交线程、不调用 ByteIO 写：在回调线程直接把 `Prepared` 置回 `Live` 并投递 `Event::StopResult`；Page 盘成功时先调用 `flush_page()`，失败把有效状态降为失败；
  - 删除开始时排队中的 `StopResult` 作业不再执行接管/回滚，记录留给本次删除的 `Adopt` / `Discard`；关闭时提交线程仍按先到顺序做完已入队作业再退出；
  - 删除与关闭都通过 join 提交线程保证已开始的写回完成。
- `AppKernel` 在 `on_event` 返回后发送 `StopResponse`；`BackendRust` 不发送应答。

### 8.6 删除、冷拔、关闭

- 主动删除进入 `Removing` 后停止新准入。等待 `AkRemoveDisk` 结果期间保留写终态。删除失败且句柄仍有效时恢复运行和停止准备，继续提交。删除成功后，剩余暂存统一执行 `Adopt` 或 `Discard`。
- `DeviceRemoved` 使句柄失效，系统冷拔后由应用调用 `remove()` 回收访问资源；接管失败恢复暂存，重试时无需再次删除 AK 盘。完成本地回收后进入 `Closed`。
- 会话关闭按 §3.4 先处理已入队的提交，再执行逐盘拆除。未完成的停止准备随剩余暂存一起丢弃。

## 9. 诊断与统计

### 9.1 `Session::snapshot()`

```rust
pub struct SessionSnapshot {
    pub session_state_text: String,
    pub stats: SessionStats,
    pub disks: Vec<DiskSnapshot>,
}
```

`SessionStats` 由 `AkQuerySessionStats` 七项计数加当前盘数组成：`heartbeat_sent` / `command_failures` / `protocol_failures`、`responses_queued` / `responses_dropped`、`session_notices_queued` / `session_notices_dropped`、`disk_count`（当前会话内部盘表中的盘数，含建盘中的盘）。查询失败时七项计数返回 `0`，`disk_count` 仍取盘表长度。

`session_state_text()` 调用 `AkQuerySessionState`，格式化为包含
`lifecycle=... session_id=... heartbeat=... transport=... disks=... appkernel_version=... kmdf_version=... last_error=0x...`
的文本；查询失败时按本会话状态返回 `lifecycle=broken/closing/closed/unknown`。

`component_version_snapshot()` 优先读取 `AkQuerySessionState` 的版本与最大盘数字段，失败时回退 `AkQueryComponentVersions`；输出 `ComponentVersionSnapshot { appkernel_version_text, driver_version_text, max_disk_count }`，版本值为 `0` 时输出空串，`max_disk_count` 直接取 `KmdfMaxDisks`（查询失败时为 `0`）。无会话时可调用 `query_component_version_snapshot()`。

### 9.2 日志

`AkOpenParams.LogFn` 收到 `AppKernel` 日志后写入会话内日志缓存；`log_lines()` 返回当前缓存，最多保留最近 `MAX_LOG_LINES = 256` 行。

### 9.3 `BackendDiagnosticHandle`

`Session::diagnostic_handle()` 返回只持 `Weak<SessionInner>` 的句柄，不会延长会话生命周期。

- `try_snapshot() -> Option<BackendDiagnosticSnapshot>`：只用 `try_lock`，任何所需锁忙碌或会话已销毁时返回 `None`。字段：`captured_micros`、`session_available` / `session_open`、`session_state_text`、`session_id`、`heartbeat_running` / `transport_ready` / `session_last_error`、`closing` / `stop_requested` / `broken`、`event_queue_available` / `event_queue_depth` / `event_queue_capacity`、`disk_map_available` / `disk_count` / `disk_running_count`、`pending_write_fragments_total`、`appkernel_stats_available` 加七个计数、`responses_observed`。
- `try_worst_disk_wait_state() -> Option<DiskWaitSnapshot>`：对每个有句柄的盘调用 `AkQueryDiskWaitState`，返回 `Stage != Idle` 且 `stage_elapsed_ms` 最大的盘；没有等待或盘表/盘锁忙碌时返回 `None`。字段与 `AK_DISK_WAIT_STATE` 对应。

## 10. 错误模型

| 类型 | 变体 / 字段 | 说明 |
| --- | --- | --- |
| `SessionError` | `InvalidConfig`、`AppKernel(i32)`、`Win32(u32)` | 打开会话失败 |
| `BackendError` | `InvalidParameter`、`SessionNotOpen` | 仅 `DiskCallbacks` 接口错误 |
| `CreateDiskError` | `kind: CreateDiskErrorKind` | 建盘失败；访问资源仍归应用所有，`BackendRust` 不回传应用类型 |
| `CreateDiskErrorKind` | `InvalidConfig`、`MediaSizeMismatch`、`DeviceIdInUse`、`NoFreeDeviceId`、`AppKernel(i32)`、`SessionClosing` | 建盘失败原因 |
| `RemoveError` | `SessionClosing`、`DiskCreating`、`RemoveFailed(i32)` | 删除失败 |
| `NotifyError` | `SessionClosing`、`DiskGone`、`NotRunning`、`AppKernel(i32)` | 数据变化通知失败 |

所有 `AppKernel(i32)` 保留 `AK_STATUS` 原始值（例如版本不匹配的 `STATUS_REVISION_MISMATCH` 为 `0xC0000059`）。

## 11. 与 `AppKernel` 的调用流程

1. 应用创建并持有 `Media`（实现 `ByteIo + DiskCallbacks`）或其它符合访问契约的对象；调用 `host_media::attach_media(media)` 取得互斥的 `DiskAccess`（Slot ByteIO 或 Page Section）与独立回调。也可以不通过 `host_media::Media`，直接组装 `DiskAccess` 与 `DiskCallbacks`。
2. 调用 `Session::open(config)`；BackendRust 调用 `AkOpen` 并启动通知线程。
3. 调用 `Session::create_disk(params, access, callbacks)`；BackendRust 注册盘对象、调用 `AkCreateDisk` 并传入 `AK_DISK_OPS` 与 `disk_ctx`。
4. Slot 盘由 ByteIO 回调提供读和写提交，Page 盘只接收写事件并由驱动通过 Section 服务 I/O；BackendRust 内部维护槽缓冲池、暂存记录、overlay 读视图和每盘提交线程。
5. 宿主通过 `Session::next_event` 消费四类事件；`DiskOnline` / `DiskRemoved` 应答只累计诊断中的 `responses_observed`。
6. 收到 `StopRequest` / `StopResult` 时宿主不需要调用删除或自行写回：准备在回调内同步完成；有暂存时的裁决写回由本盘提交线程完成后投递 `StopResult` 事件，没有暂存时在回调线程直接完成状态迁移并投递事件。
7. 宿主通过 `Disk::snapshot()`、`Session::snapshot()` 或 `BackendDiagnosticHandle` 读取状态。
8. 宿主调用 `Disk::remove(policy)` 收尾；若系统已先送 `DeviceRemoved`，同样调用 `remove(policy)` 回收。应用仍持有 `Media`：网络盘若 `adopted_count()`/`cache_busy()` 非零，继续持有到排空或显式丢弃后再释放。
9. 宿主调用 `Session::close()` 完成受控关闭；返回后即可释放会话 `Arc` 及相关资源。

## 12. 接入注意事项

- 访问能力容量非零且能被 `sector_size` 整除，否则建盘返回 `MediaSizeMismatch`。
- `Disk` 的行为以对象身份为准；不要用被复用的 `device_id` 当作唯一对象标识。
- `device_id = None` 只在本会话盘表内分配，不扫描系统设备。
- Slot 的 ByteIO 必须满足并发契约（`ByteIo: Send + Sync`）；提供者负责实例级并发线性化，BackendRust 可以并发调用读和提交写。
- Page 盘不提供数据面 ByteIO 回调；其读写由驱动通过 `MediaSection` 完成，`flush_page` 负责确认刷写与同步。
- 有暂存时 `StopResult` 的写回在盘提交线程异步完成，完成后再把停止状态置回 `Live` 并投递事件；没有暂存时在回调线程直接完成状态迁移并投递事件；`on_event` 不等待慢介质写回。
- 回调内不要调用 `Session::close`、`Disk::remove` 或 `notify_data_changed`；把控制动作排到回调之外。
- 有未提交暂存时，宿主判断“是否还有未写回数据”使用 `cache_busy || pending_write_fragments > 0`，网络盘还要检查 `adopted_count()`。
- `close()` 不回写暂存，只按 `Discard` 收尾；需要保留数据时先逐盘 `remove(RemovePolicy::Adopt)`。
- `ByteIO` 的 `flush` 边界属于提供者；BackendRust 正常提交只调用 `write_at`，不额外宣称持久化。持久化确认由介质实现（例如 `RawFileMedia::flush`、插件 `byteio_flush`、网络缓存 flush）在 `Adopt`/宿主操作中完成。
