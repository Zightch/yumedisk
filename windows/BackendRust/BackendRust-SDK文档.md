# BackendRust SDK 文档

本文档面向 `BackendRust` 的宿主接入方，描述当前公开面、参数、事件、诊断字段和调用流程。模型说明见
[`docs/projects/backendrust/model.md`](../../docs/projects/backendrust/model.md)。

## 1. 定位

`BackendRust` 以 `backend_rust` crate 交付，是冻结的 `AppKernel 0.1.2.2` C ABI 的安全 Rust 包装层。
它把磁盘读写、系统事件和写入暂存接入 Rust：

- 公开面只有四个概念：`Session`、`Disk`、`Media`、`Event`。
- 除包装 `AppKernel` 外，自身只通过**暂存**保管“应用已经确认、但还没写进介质”的写数据，并按系统裁决提交或丢弃。
- 不负责系统可见盘路径枚举、具体介质实现、UI、文件系统组织。
- 不引入 async runtime；线程由同步线程、互斥锁和条件变量推进。

## 2. 公开面总览

crate 根导出：

- 核心对象：`Session`、`Disk`、`Media`、`Event`
- 配置与参数：`SessionConfig`、`DiskParams`、`RemovePolicy`
- 快照与统计：`SessionSnapshot`、`SessionStats`、`DiskSnapshot`、`DiskWaitSnapshot`、
  `BackendDiagnosticSnapshot`、`ComponentVersionSnapshot`、`CloseReport`、`BackendDiagnosticHandle`
- 无会话查询：`query_component_version_snapshot()`，返回驱动版本与最大盘数；失败返回默认值（`max_disk_count = 0`）
- 错误：`SessionError`、`CreateDiskError`、`CreateDiskErrorKind`、`BackendError`、`RemoveError`、`NotifyError`（`BackendError` 只用于 `Media` 接口）
- 常量：`SECTOR_ALIGNMENT_BYTES`、`DEFAULT_SECTOR_SIZE`、`DEFAULT_QUEUE_DEPTH`、
  `DEFAULT_WRITE_SLOT_BYTES`、`DEFAULT_READ_WORKER_COUNT`、`DEFAULT_WRITE_WORKER_COUNT`、
  `DEFAULT_ACK_BATCH_MAX_RANGES`、`DEFAULT_FRIENDLY_NAME`、
  `DEFAULT_INITIAL_RESPONSE_QUEUE_CAPACITY`、`DEFAULT_INITIAL_SESSION_NOTICE_QUEUE_CAPACITY`、
  `FRIENDLY_NAME_MAX_CODE_UNITS`、`MAX_ACK_BATCH_MAX_RANGES`、`MAX_LOG_LINES`、
  `MAX_SLOT_BUFFERS`、`STAGING_BACKLOG_MIN`、`STAGING_BACKLOG_MAX`、`STAGING_BACKLOG_QUEUE_FACTOR`

## 3. `Session`

`Session` 内部持有 `Arc<SessionInner>`，实现 `Send + Sync`，所有方法取 `&self`。会话是
一次性对象：关闭后所有入口按关闭处理，不能重新打开。

```rust
impl Session {
    pub fn open(config: SessionConfig) -> Result<Session, SessionError>;
    pub fn create_disk(
        &self,
        params: DiskParams,
        media: Arc<dyn Media>,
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
3. 启动每会话一条通知线程，轮流调用 `AkPollResponse` 和 `AkPollSessionNotice`。
   启动失败时关闭已打开的 AK 会话，返回 `SessionError::Win32(code)`。

### 3.2 `create_disk`

- 入口先校验 `DiskParams` 与 `Media::size_bytes()`，再分配 `device_id`。
- 校验通过后先创建盘对象并加入会话盘表，再调用 `AkCreateDisk`，因此建盘 `Starting` 窗口内到达的
  `StopRequest` / `DeviceRemoved` 不会丢失，`on_event` 回调仍能访问盘的内部对象。
- 失败时从会话盘表移除对象，把 `Arc<dyn Media>` 放进错误，可用
  `CreateDiskError::into_media()` 取回。
- `params.device_id` 为 `None` 时从 `1` 开始寻找最小空闲编号；显式值允许 `0` 和大于 `254` 的值。
- 建盘完成前该盘只存在于会话内部盘表，`Session::disks()`、`Session::snapshot()` 不列出建盘中的盘；
  建盘成功后进入 `Running`。若创建期间已冷拔，则进入 `Detached`，不再发布已失效的句柄。对尚未完成建盘的内部盘调用拆除返回
  `RemoveError::DiskCreating`。
- 建盘和关闭共用同一把互斥锁串行：建盘进行中时 `close()` 等待建盘结束；关闭中或关闭后的建盘返回
  `CreateDiskErrorKind::SessionClosing`。会话已失效（Broken）时建盘返回
  `CreateDiskErrorKind::AppKernel(AK_STATUS_DEVICE_NOT_READY)`。

### 3.3 `next_event`

- 单消费者阻塞等待；`timeout == None` 一直等，`Some(d)` 超时返回 `None`。
- 事件队列容量取 `SessionConfig.initial_response_queue_capacity`。
- 队列满时清空队列，把会话标记为失效，并投递一条
  `Event::SessionBroken { status: AK_STATUS_INSUFFICIENT_RESOURCES }`（`0xC000009A`）；
  若溢出时进入的事件本身已是 `SessionBroken`，保留它原来的 `status`。
- 会话关闭或已失效且队列为空时，`next_event` 返回 `None`。
- 会话关闭、失效或事件到达会唤醒等待者。

### 3.4 `close`

`close()` 幂等，只有一个调用者推进清理，其余调用者等待到清理完成后返回同一份 `CloseReport`；
关闭者中途 panic 会释放串行锁，后续调用返回默认报告，避免重复调用 AK。正常关闭按以下顺序完成。

1. 在事件队列锁内将会话置为 Closing，唤醒事件和磁盘等待者。
2. 唤醒并 join 通知线程。
3. 逐盘等待已入队提交完成并 join 提交线程，按 `RemovePolicy::Discard` 拆除该盘。
4. 调用 `AkClose`，对逐盘删除失败的对象执行本地清理。
5. 清空盘表和事件队列，置会话为 Closed。

`CloseReport` 字段：

| 字段 | 说明 |
| --- | --- |
| `disks_released` | 本次关闭中通过逐盘拆除交回介质的盘数 |

`Drop for Session` 走进程退出路径：置 Closing、停通知线程、join 提交线程、丢弃暂存并调用
`Media::discard_pending`，**不调用 `AkClose`、`AkRemoveDisk`**。此时 `AppKernel` 的会话和盘句柄仍然存在，
事件线程与日志回调仍可能访问 `disk_ctx`（`DiskInner`）和 `LogCtx`（`LogBuffer`）。因此 `Drop` 保留
盘表并有意泄漏 `SessionInner`（`Arc`），不释放 `DiskInner`、介质或日志缓冲，由进程终止回收；
上述指针在会话 Drop 后继续保持有效。受控关闭显式调用 `close()`，返回后释放资源。

## 4. `Disk`

`Disk` 内部持有 `Arc<DiskInner>`，实现 `Clone`。盘的身份是 `Disk` 对象本身，不是 `device_id`；
克隆指向同一块盘。`Drop for Disk` 不删除磁盘。

```rust
impl Disk {
    pub fn device_id(&self) -> u32;
    pub fn media(&self) -> Arc<dyn Media>;
    pub fn snapshot(&self) -> DiskSnapshot;
    pub fn notify_data_changed(&self) -> Result<(), NotifyError>;
    pub fn remove(&self, policy: RemovePolicy) -> Result<Option<Arc<dyn Media>>, RemoveError>;
}
```

- `media()` 始终返回建盘时持有的同一个 `Arc<dyn Media>`；介质从建盘到删除一直由盘持有，不会借出或置空。
- `snapshot()` 返回 `DiskSnapshot`：

| 字段 | 说明 |
| --- | --- |
| `device_id` | 会话内分配的盘编号 |
| `disk_handle` | `AppKernel` 返回的 `AK_DISK_HANDLE`；建盘返回前、`DeviceRemoved` 后和拆除完成后为 `0`，`Removing` 期间可能仍保留旧句柄 |
| `disk_size_bytes` | 取自 `Media::size_bytes()` |
| `sector_size` | 逻辑扇区大小 |
| `read_only` | 是否对系统暴露为只读 |
| `cache_busy` | 取自 `Media::cache_busy()` |
| `pending_write_fragments` | 当前暂存中（`staged` 或 `committing`）的写片段数 |
| `lifecycle_text` | `creating` / `running` / `removing` / `closed` |
| `online` | 建盘完成且盘处于 `Running` 时为 `true` |

- `remove(policy)` 幂等且不消费 `self`：
  - `Ok(Some(media))`：本次调用完成拆除并交回介质。
  - `Ok(None)`：盘已被本次或别的路径拆除，按成功 no-op 处理。
  - `Err(RemoveError::SessionClosing)`：会话正在关闭或已关闭。
  - `Err(RemoveError::DiskCreating)`：建盘尚未完成，本次不取得删除权、不改变盘状态。
  - `Err(RemoveError::RemoveFailed(status))`：`AkRemoveDisk` 返回非 `SUCCESS` 且非 `NOT_FOUND` 的状态
    （例如 `AK_STATUS_DEVICE_BUSY`），或 `Adopt` 时 `adopt_pending` 失败
    （映射为 `AK_STATUS_UNSUCCESSFUL`）。`AkRemoveDisk` 失败时盘保持可用并可重试；
    `adopt_pending` 失败时暂存记录放回暂存，可再次 `remove(Adopt)` 重试。
- `remove` 统一拆除流程：
  1. 建盘未完成时返回 `DiskCreating`；否则取得删除权；其他并发 `remove` 等待并返回 `Ok(None)`。
  2. 设置盘为 Removing，拒绝新暂存和直写，作废未完成的停止准备。
  3. 非 `DeviceRemoved` 且尚未移除时调用一次 `AkRemoveDisk`；`SUCCESS` 和 `NOT_FOUND` 都按已移除处理。
  4. 关闭并 join 本盘提交线程：拆除开始后排队中的提交事件/停止接管作业不再执行，未写入的暂存记录
     退回 `staged`，统一交给本条目的 `Adopt` / `Discard`；正在执行的那一片介质写允许完成。
  5. 等待在途介质拷贝、读租约和直写占用归零。
  6. 取走全部暂存记录：`Adopt` 调 `Media::adopt_pending`，`Discard` 调 `Media::discard_pending` 并丢弃记录。
  7. 从会话盘表摘除并返回介质；`DiskSnapshot.disk_handle` 随拆除完成变为 `0`。
  8. `DeviceRemoved` 已使盘解绑时不再调用 `AkRemoveDisk`。
- `notify_data_changed()` 要求盘存在且处于运行态：
  - 会话关闭/已关闭：`NotifyError::SessionClosing`
  - 盘处于 `Creating`（句柄未就绪）、或 `AkQueryDiskState` 显示非 `Running`：`NotifyError::NotRunning`
  - 盘已 `DeviceRemoved`、正在拆除或已拆除：`NotifyError::DiskGone`
  - `AkQueryDiskState` / `AkNotifyDiskDataChanged` 其他失败：`NotifyError::AppKernel(status)`
  - 成功返回 `Ok(())`。

## 5. `Media`

```rust
pub trait Media: Send + Sync + 'static {
    fn size_bytes(&self) -> u64;
    fn read_locked(&self, offset: u64, buffer: &mut [u8]) -> Result<(), BackendError>;
    fn write_locked(&self, offset: u64, data: &[u8]) -> Result<(), BackendError>;

    fn source_ptr(&self, offset: u64, length: usize) -> Option<*const u8> { None }
    fn target_ptr(&self, offset: u64, length: usize) -> Option<*mut u8> { None }
    fn cache_busy(&self) -> bool { false }
    fn discard_pending(&self) {}
    fn adopt_pending(&self, writes: Vec<(u64, Vec<u8>)>) -> Result<usize, BackendError> {
        let count = writes.len();
        for (offset, data) in writes {
            self.write_locked(offset, &data)?;
        }
        Ok(count)
    }
    fn adopted_count(&self) -> usize { 0 }
    fn media_section_handle(&self) -> Option<u64> { None }
}
```

`BackendError` 只作为 `Media` 接口错误类型导出（当前变体：`InvalidParameter`、`SessionNotOpen`），
不用于 `Session` / `Disk` 的错误返回。

| 方法 | 语义 |
| --- | --- |
| `size_bytes` | 介质总容量；建盘时作为 `DiskSizeBytes` |
| `read_locked` | 按偏移读；越界由 `BackendRust` 在调用前拒绝 |
| `write_locked` | 按偏移写；成功表示介质已接受写入并承担后续一致性 |
| `source_ptr` | 读直通地址；`None` 或空指针表示只能 `read_bytes` 拷贝 |
| `target_ptr` | 写直通地址；`None` 或空指针表示只能 `stage_write` 暂存 |
| `cache_busy` | 仅用于 `DiskSnapshot` 展示 |
| `discard_pending` | `Discard` 拆除、会话关闭或 `Session` Drop 时调用，丢弃介质未写回数据 |
| `adopt_pending` | 有暂存记录的 `Adopt` 拆除或 `StopResult(0)` 时接管暂存记录；默认实现按顺序 `write_locked` 并返回条数 |
| `adopted_count` | 接管缓冲中尚未写回后端的记录数 |
| `media_section_handle` | 返回非 `0` 句柄时该盘走页交付；句柄生命周期需覆盖整块盘 |

直通地址在整个盘生命周期内保持不变。`source_ptr` / `target_ptr` 的租约冲突由 `BackendRust` 用
盘锁保护的读源、读拷贝和直写计数协调。读租约存在时 `write_target` 返回
`AK_STATUS_NOT_SUPPORTED`，直写占用存在时 `read_source` 返回 `AK_STATUS_NOT_SUPPORTED`；两者都与暂存
覆盖区间冲突时同样回落拷贝或暂存。

## 6. 配置与校验

### 6.1 `SessionConfig`

```rust
pub struct SessionConfig {
    pub initial_response_queue_capacity: u32,
    pub initial_session_notice_queue_capacity: u32,
}
```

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

容量取自 `media.size_bytes()`。`Media::size_bytes()` 为 `0` 或不能被 `sector_size` 整除时返回
`CreateDiskErrorKind::MediaSizeMismatch`；其他参数非法（含与 KMDF / AppKernel 相同的上限）返回
`CreateDiskErrorKind::InvalidConfig`。

`ack_batch_max_ranges` 上限对应驱动侧 `128`。`queue_depth` 同时决定暂存背压阈值：
`limit = clamp(queue_depth × 4, 64, 256)`。暂存片段数达到 `limit` 进入背压态，降到
`limit / 2` 才退出；背压态会暂停发放新的直写/读源地址租约，需要让当前 AK 批次继续推进时允许暂存暂时超过
`limit`，详见 §8.4。

## 7. 事件 `Event`

```rust
pub enum Event {
    SessionBroken { status: i32 },
    StopRequest { disk: Disk, attempt: u32 },
    StopResult { disk: Disk, attempt: u32, status: i32 },
    DeviceRemoved { disk: Disk },
}
```

- `SessionBroken`：收到 `AkSessionNoticeBroken`、通知线程轮询返回非 `AK_STATUS_NOT_FOUND` 的错误、
  惰性提交线程启动失败，或事件队列溢出时投递；会话标记失效。
- `StopRequest`：`on_event(StopRequest)` 被接受（返回 `Handled`，盘已进入 `Prepared`）后投递；
  `attempt` 取自事件 `Flags`。被拒绝（`NotHandled` / `Failed`）时不投递。
- `StopResult`：同一 `attempt` 的 `StopResult` 完成写回或回滚（或没有暂存记录、直接完成状态迁移）后投递；
  `status` 为原始 `AK_STATUS`。`attempt` 不匹配的结果被忽略，不投递事件。
- `DeviceRemoved`：`on_event(DeviceRemoved)` 使盘的 AK 绑定失效并投递事件。正在建盘或删除的调用仍负责完成本次操作。

`AkResponse`（`DiskOnline` / `DiskRemoved`）不进事件流，只累计诊断中的 `responses_observed`；
`write_event_finished` 也不进事件流，它直接驱动整事件提交或丢弃。

## 8. 运行行为

### 8.1 线程

- 每会话一条通知线程：`AkPollResponse` / `AkPollSessionNotice`；响应只更新诊断统计；
  `Broken` 通知投递 `SessionBroken` 并标记会话失效；轮询返回 `NOT_FOUND` 时线程干净退出，
  返回其他错误时把会话标记失效、投递 `SessionBroken { status }` 并退出。空闲时通过 `park_timeout` 等待最多 50 ms，
  `close()` 和 `Drop` 通过 `unpark` 唤醒。
- 每盘至多一条提交线程，惰性创建：
  - 第一次有成功终态、需要写进介质的暂存记录时创建；
  - 第一次收到匹配、且仍有暂存记录要写回/接管的 `StopResult` 时创建；
  - 无暂存记录的 `StopResult` 直接在回调线程完成状态迁移，不创建线程、不调用介质；
  - 纯直写盘、页交付盘在没有数据面暂存且没有带暂存的 `StopResult` 时不创建。
- 删除和关闭都 join 本盘提交线程；关闭时提交线程先处理完已入队任务再退出；`remove` 进入拆除后
  排队中的提交/停止接管作业不再执行（退回 `staged` 交给拆除策略），已开始的介质写允许完成。
- 不引入 async runtime。

### 8.2 `AK_DISK_OPS` 回调

槽路径注册全部回调；页交付盘（`media_section_handle()` 返回非零）只注册 `on_event`，其余为空，
并向 `AkDiskParams` 填 `PageDelivery = 1` 与 `MediaSection`。

| 回调 | 行为 |
| --- | --- |
| `read_bytes` | 锁外读介质，在盘锁内按接受顺序叠加暂存数据。直写占用期间等待。 |
| `read_source` | 非空、无背压、无直写或提交冲突、无暂存覆盖时借出读地址。 |
| `release_read_sources` | 归还读源租约并唤醒等待者。 |
| `write_target` | 盘允许写入、长度非零、无背压、无读源、读拷贝、提交及暂存覆盖冲突时按 AK 写线程登记直写租约。 |
| `release_write_targets` | 同一写线程按批次归还直写租约并唤醒等待者。 |
| `acquire_write_slot_buffer` | 从每盘槽缓冲池按容量取块；无匹配则分配；最多缓存 64 块 |
| `release_write_slot_buffer` | 按容量归还槽缓冲；池满则释放 |
| `stage_write` | 校验载荷范围、序号和同事件分片一致性。通过准入后接管原槽并按接受顺序编号。替换缓冲区保持为空，失败时原槽归 AK 回收。 |
| `write_event_finished` | 盘可提交时 `SUCCESS` 整事件转 `committing` 并交给提交线程；非 `SUCCESS` 整事件丢弃 |
| `on_event` | 同盘串行、跨盘并发：`StopRequest` 同步准备；`StopResult` 有暂存时校验并入提交队列、无暂存时当场完成状态迁移；`DeviceRemoved` 标记移除 |

直写能力在盘创建时通过 `Media::target_ptr(0, 1).is_some()` 探测。回调参数非法返回
`AK_STATUS_INVALID_PARAMETER`；`stage_write` / `write_target` 在盘已关闭、移除、`Prepared` 或会话
关闭/失效时返回 `AK_STATUS_CANCELLED`，`read_bytes` 在盘已关闭或移除时返回
`AK_STATUS_CANCELLED`；介质读写失败返回 `AK_STATUS_UNSUCCESSFUL`。

### 8.3 暂存状态与读视图

暂存集合仅保存待定和正在提交的记录。提交成功、丢弃、拒绝或接管完成后直接移除记录。

- 同一写事件内 `TotalSeq` 必须一致；重复 `Seq` 返回 `AK_STATUS_INVALID_PARAMETER`。
- `pending_write_fragments` 只统计尚未到终态（`staged`、`committing`）的片段。
- 读视图按接受序叠加所有 `staged` 和 `committing` 片段。
- 同一写事件内按接受序写入介质。
- 提交失败时把该事件尚未提交的片段放回 `staged`。
- 提交线程在 `Draining` 阶段停止借出新地址，等待旧租约归还。仍有读源租约时允许拷贝读完成同批剩余槽，
  最后一个读源归还后停止新拷贝。直写能力介质还需等已开始的拷贝完成。普通介质允许已开始的拷贝与提交并行。
- `Writing` 阶段阻止新读拷贝和新租约。介质操作在锁外执行，结束后恢复 `Idle` 并唤醒等待者。
- 惰性启动提交线程失败时保留暂存并报告 `SessionBroken`，避免从 AK 回调跨 FFI 展开异常。

### 8.4 背压态（暂存满）

暂存片段数 `pending_fragments` 达到 `limit = clamp(queue_depth × 4, 64, 256)` 时进入背压态；
降到低水位 `limit / 2` 时退出，由 BackendRust 内部管理，不依赖驱动超时或重试。

- 背压态暂停发放新的裸指针租约：`write_target` 与 `read_source` 返回 `NOT_SUPPORTED`
  （`write_target` 失败后驱动回落 `stage_write`；`read_source` 失败后回落 `read_bytes` 拷贝）。
- AK 写线程先处理新槽，再交付同一批中的 `Closed[]`。如果没有可独立推进的提交，允许继续收槽，
  让当前事件取得其余分片和终态。
- AK 写线程持有直写租约时也可以继续收槽，直到它能重投 ACK 并归还租约。其他线程不能借用这份租约绕过等待。
- 有可提交记录且当前线程没有直写租约时，等待提交腾出空间。每次唤醒重新检查盘状态、提交资格与水位。
- `limit` 是背压水位，无法单独推导暂存内存峰值。超限期间仍按实际片段数报告 `pending_write_fragments`。
  达到低水位后重新允许借出地址。背压本身不向系统返回写错误，也不依赖定时重试。

### 8.5 停止

- `StopRequest(attempt)`：
  - 盘处于 `Creating` 或 `Running` 时同步进入 `Prepared { attempt }`，当场完成、不写介质，拒绝新暂存和直写，返回 `Handled`；
  - 新 `attempt` 在 `Prepared` 期间到达时替换旧准备并重新准备；
  - 盘已解绑或正在拆除时返回 `NotHandled`；会话关闭/失效返回 `Failed`；均保留盘与句柄。
- `StopResult(attempt, status)`：
  - `attempt` 不匹配或盘不存在未完成准备时忽略；
  - 有暂存时 `on_event` 校验后把 `CommitJob::StopResult` 放入本盘提交队列，立即返回 `Handled`，不等待写回；
  - 提交线程执行写回：`status == 0` 走 `Media::adopt_pending`，`status != 0` 走 `Media::write_locked`；
    失败时把未提交记录放回 `staged`；
  - 写回完成后在盘锁内检查同一 `attempt` 与生命周期，把 `Prepared { attempt }` 置回 `Live`，
    再投递 `Event::StopResult`；
  - 没有暂存记录的裁决不创建提交线程、不调用介质：在回调线程直接把 `Prepared` 置回 `Live`
    并投递 `Event::StopResult`；
  - 删除开始时排队中的 `StopResult` 作业不再执行接管/回滚，记录留给本次删除的 `Adopt` / `Discard`；
    关闭时提交线程仍按先到顺序做完已入队作业再退出；
  - 删除与关闭都通过 `shutdown_commit_thread` join 提交线程，保证已开始的写回完成。
- `AppKernel` 在 `on_event` 返回后发送 `StopResponse`；`BackendRust` 不发送应答。

### 8.6 删除、冷拔、关闭

- 主动删除进入 `Removing` 后停止新准入。等待 `AkRemoveDisk` 结果期间保留写终态。
  删除失败且句柄仍有效时恢复运行和停止准备，继续提交。删除成功后，剩余暂存统一执行 `Adopt` 或 `Discard`。
- `DeviceRemoved` 使句柄失效，系统冷拔后由应用调用 `remove()` 回收介质。接管失败恢复暂存，
  重试时无需再次删除 AK 盘。完成本地回收后进入 `Closed`。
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

`SessionStats` 由 `AkQuerySessionStats` 七项计数加当前盘数组成：

| 字段 | 说明 |
| --- | --- |
| `heartbeat_sent` / `command_failures` / `protocol_failures` | `HeartbeatSent` / `CommandFailures` / `ProtocolFailures` |
| `responses_queued` / `responses_dropped` | `ResponsesQueued` / `ResponsesDropped` |
| `session_notices_queued` / `session_notices_dropped` | `SessionNoticesQueued` / `SessionNoticesDropped` |
| `disk_count` | 当前会话内部盘表中的盘数（含建盘中的盘） |

`AkQuerySessionStats` 查询失败时七项计数返回 `0`，`disk_count` 仍取盘表长度。

`session_state_text()` 调用 `AkQuerySessionState`，格式化为包含
`lifecycle=... session_id=... heartbeat=... transport=... disks=... appkernel_version=... kmdf_version=... last_error=0x...`
的文本；查询失败时按本会话状态返回 `lifecycle=broken/closing/closed/unknown`。

`component_version_snapshot()` 优先读取 `AkQuerySessionState` 的版本与最大盘数字段，失败时回退
`AkQueryComponentVersions`；输出
`ComponentVersionSnapshot { appkernel_version_text, driver_version_text, max_disk_count }`，
版本值为 `0` 时输出空串，`max_disk_count` 直接取 `KmdfMaxDisks`（查询失败时为 `0`）。

```rust
pub struct ComponentVersionSnapshot {
    pub appkernel_version_text: String,
    pub driver_version_text: String,
    pub max_disk_count: u32,
}
```

无会话时可调用 crate 根导出的 `query_component_version_snapshot()`：内部通过
`AkQueryComponentVersions` 查询当前驱动并映射到同一个快照，失败返回默认值
（版本文本为空串，`max_disk_count = 0`）。

### 9.2 日志

`AkOpenParams.LogFn` 收到 `AppKernel` 日志后写入会话内日志缓存；`log_lines()` 返回当前缓存，
最多保留最近 `MAX_LOG_LINES = 256` 行。

### 9.3 `BackendDiagnosticHandle`

`Session::diagnostic_handle()` 返回只持 `Weak<SessionInner>` 的句柄，不会延长会话生命周期。

- `try_snapshot() -> Option<BackendDiagnosticSnapshot>`：只用 `try_lock`，任何所需锁忙碌或会话已
  销毁时返回 `None`。`BackendDiagnosticSnapshot` 字段：

| 字段 | 说明 |
| --- | --- |
| `captured_micros` | 采集时刻（Unix 微秒） |
| `session_available` / `session_open` | 会话对象存在 / 处于打开态 |
| `session_state_text` | 缓存的 `AkSessionState` 文本；无缓存或会话非打开态时为本地状态文本 |
| `session_id` | 缓存状态中的会话 id；无缓存时为 `0` |
| `heartbeat_running` / `transport_ready` / `session_last_error` | 缓存状态中的运行位与最近错误；无缓存时为 `false` / `0` |
| `closing` / `stop_requested` | 会话不处于打开态（`Closing` 或 `Closed`），两个字段取值相同 |
| `broken` | 会话失效标记 |
| `event_queue_available` / `event_queue_depth` / `event_queue_capacity` | 事件队列 |
| `disk_map_available` / `disk_count` / `disk_running_count` | 盘表与运行盘数 |
| `pending_write_fragments_total` | 全部盘暂存中的写片段数（`staged` + `committing`） |
| `appkernel_stats_available` 加七个 `u64` 计数 | 缓存的 `AK_SESSION_STATS` 原值 |
| `responses_observed` | 通知线程已消费的 `AkResponse` 数量 |

- `try_worst_disk_wait_state() -> Option<DiskWaitSnapshot>`：对每个有句柄的盘调用
  `AkQueryDiskWaitState`，返回 `Stage != Idle` 且 `stage_elapsed_ms` 最大的盘；没有等待或盘表/盘锁
  忙碌时返回 `None`。`DiskWaitSnapshot` 字段与 `AK_DISK_WAIT_STATE` 对应：
  `stage`、`disk_handle`、`client_token`、`generation`、`stage_start_tick`、`stage_elapsed_ms`、
  `host_callbacks_active`、`workers_total`、`workers_remaining`。

## 10. 错误模型

| 类型 | 变体 / 字段 | 说明 |
| --- | --- | --- |
| `SessionError` | `InvalidConfig`、`AppKernel(i32)`、`Win32(u32)` | 打开会话失败 |
| `BackendError` | `InvalidParameter`、`SessionNotOpen` | 仅 `Media` 接口错误 |
| `CreateDiskError` | `kind: CreateDiskErrorKind`、`into_media()` | 建盘失败；媒体总在错误内 |
| `CreateDiskErrorKind` | `InvalidConfig`、`MediaSizeMismatch`、`DeviceIdInUse`、`NoFreeDeviceId`、`AppKernel(i32)`、`SessionClosing` | 建盘失败原因 |
| `RemoveError` | `SessionClosing`、`DiskCreating`、`RemoveFailed(i32)` | 删除失败 |
| `NotifyError` | `SessionClosing`、`DiskGone`、`NotRunning`、`AppKernel(i32)` | 数据变化通知失败 |

所有 `AppKernel(i32)` 保留 `AK_STATUS` 原始值（例如版本不匹配的 `STATUS_REVISION_MISMATCH` 为
`0xC0000059`）。

## 11. 与 `AppKernel` 的调用流程

1. 宿主创建 `Media`，调用 `Session::open(config)`；`BackendRust` 调用 `AkOpen` 并启动通知线程。
2. 宿主调用 `Session::create_disk(params, media)`；`BackendRust` 注册盘对象、调用 `AkCreateDisk`
   并传入 `AK_DISK_OPS` 与 `disk_ctx`。
3. `AppKernel` 通过回调委托读、写暂存、直通租约和盘级事件；`BackendRust` 内部维护槽缓冲池、
   暂存记录、overlay 读视图和每盘提交线程。
4. 宿主通过 `Session::next_event` 消费四类事件；`DiskOnline` / `DiskRemoved` 应答只累计诊断中的 `responses_observed`。
5. 收到 `StopRequest` / `StopResult` 时宿主不需要调用删除或自行写回：准备在回调内同步完成；
   有暂存时的裁决写回由本盘提交线程完成后投递 `StopResult` 事件，没有暂存时在回调线程直接完成状态迁移并投递事件。
6. 宿主通过 `Disk::snapshot()`、`Session::snapshot()` 或 `BackendDiagnosticHandle` 读取状态。
7. 宿主调用 `Disk::remove(policy)` 回收介质；若系统已先送 `DeviceRemoved`，同样调用 `remove(policy)`
   回收，不需要再调 `AkRemoveDisk`。
8. 宿主调用 `Session::close()` 完成受控关闭；返回后即可释放会话 `Arc` 及相关资源。

## 12. 接入注意事项

- `Media::size_bytes()` 非零且能被 `sector_size` 整除，否则建盘返回 `MediaSizeMismatch`。
- `Disk` 的行为以对象身份为准；不要用被复用的 `device_id` 当作唯一对象标识。
- `device_id = None` 只在本会话盘表内分配，不扫描系统设备。
- `read_source` / `write_target` 返回的指针在盘生命周期内保持不变。
- 页交付盘不提供数据面回调；其读写由驱动通过 `MediaSection` 完成。
- 有暂存时 `StopResult` 的写回在盘提交线程异步完成，完成后再把停止状态置回 `Live` 并投递事件；
  没有暂存时在回调线程直接完成状态迁移并投递事件；`on_event` 不等待慢介质写回。
- 回调内不要调用 `Session::close`、`Disk::remove` 或 `notify_data_changed`；把控制动作排到回调之外。
- 有未提交暂存时，宿主判断“是否还有未写回数据”使用
  `cache_busy || pending_write_fragments > 0`。
- `close()` 不回写暂存，只按 `Discard` 收尾；需要保留数据时先逐盘 `remove(RemovePolicy::Adopt)`。
