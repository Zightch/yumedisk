# BackendRust SDK 文档

本文档面向 `BackendRust` 的宿主接入方，描述当前公开面、参数说明、调用流程和接入注意事项。

## 1. 定位

`BackendRust` 是 `AppKernel` 的 Rust 宿主库，以 `backend_rust` crate 交付。

当前职责范围：

- 负责：
  - `AppKernel` session 打开、关闭、状态查询
  - N 盘运行时持有
  - 写槽缓冲池、staged write / commit / reject
  - 介质直通的租约计数（读地址、写目标地址）
  - 建盘、删盘、全删盘
  - 日志、统计、调试快照、诊断句柄
- 不负责：
  - UI
  - 表单解析
  - 路径对话框
  - 具体介质类型选择
  - 介质内部的缓存、压缩、预读、确认链
  - 系统可见盘路径枚举
  - 系统盘路径发现

核心原则：

- `BackendRust` 只把 `Media` 看作“随机读写逻辑块设备”。
- 具体 `Media` 由宿主创建，再把所有权移交给 `BackendRust`。
- 建盘成功的 runtime 状态由 `target_id / lifecycle_text / online` 表达，不依赖系统设备路径枚举。

## 2. 公开面

当前 crate 根导出只有以下内容。

### 2.1 类型

- `BackendContext`
- `BackendDiagnosticHandle`
- `BackendError`
- `Media`
- `AdoptOutcome`
- `StopSettleOutcome`
- `SessionConfig`
- `DiskConfig`
- `ManagedDiskResponse`
- `ManagedDiskResponseType`
- `ManagedSessionNotice`
- `ManagedSessionNoticeType`
- `ManagedDiskEvent`
- `ManagedDiskEventType`
- `ManagedDiskSnapshot`
- `BackendStatsSnapshot`
- `BackendDiagnosticSnapshot`
- `AkStatusCode`
- `DebugSnapshot`
- `ComponentVersionSnapshot`

### 2.2 常量

- `SECTOR_ALIGNMENT_BYTES`
- `DEFAULT_SECTOR_SIZE`
- `DEFAULT_QUEUE_DEPTH`
- `DEFAULT_WRITE_SLOT_BYTES`
- `DEFAULT_READ_WORKER_COUNT`
- `DEFAULT_WRITE_WORKER_COUNT`
- `DEFAULT_ACK_BATCH_MAX_RANGES`
- `DEFAULT_HEARTBEAT_INTERVAL_MS`
- `DEFAULT_INITIAL_RESPONSE_QUEUE_CAPACITY`
- `DEFAULT_INITIAL_SESSION_NOTICE_QUEUE_CAPACITY`
- `YUMEDISK_MIN_TARGET_ID`
- `YUMEDISK_MAX_USABLE_TARGET_ID`
- `YUMEDISK_MAX_TARGETS`
- `STOP_ACK_TIMEOUT`
- `STOP_ADOPT_TIMEOUT`

`STOP_ACK_TIMEOUT` 是 `3` 秒，对应驱动 `YUME_STOP_ACK_TIMEOUT_MS`；宿主不拿它做自己的
等待上限。`STOP_ADOPT_TIMEOUT` 是 `2` 秒，是宿主侧接管 staging（把记录和介质取到调用方
手里）的预算，必须严格小于前者，留给 100 ms 事件轮询和 ack 传输。所有宿主必须用它作为
`settle_stop_pending()` 的超时，不要各自写一个值。

`DEFAULT_READ_SPLIT_BYTES` 与 `DEFAULT_FRIENDLY_NAME` 在 `types` 模块内，不从 crate 根导出。

### 2.3 函数

- `validate_session_config()`
- `validate_disk_config()`
- `validate_create_disk_inputs()`
- `settle_stop_pending_with()`

`settle_stop_pending_with()` 是 `settle_stop_pending()` 的可注入版本：它把 adopt（所有权
转移，返回要回给驱动的结果和后续刷盘动作）与 ack 报错做成闭包参数，供宿主测试和异常路径
复用；生产调用使用
`BackendContext::settle_stop_pending()`。

以下内容不视为宿主公开 API：

- `appkernel::*`
- `config::build_ak_*`
- `runtime` 内部类型
- `types::DiskMetadata`
- `types::DiskQueueConfig`
- `staging::*`
- `win32::*`

## 3. `Media` trait

```rust
pub trait Media: Send + Sync + 'static {
    fn size_bytes(&self) -> u64;
    fn read_locked(&self, offset: u64, buffer: &mut [u8]) -> Result<(), BackendError>;
    fn write_locked(&self, offset: u64, data: &[u8]) -> Result<(), BackendError>;

    fn source_ptr(&self, offset: u64, length: usize) -> Option<*const u8> { None }
    fn target_ptr(&self, offset: u64, length: usize) -> Option<*mut u8> { None }
    fn cache_busy(&self) -> bool { false }
    fn discard_pending(&self) {}
    fn adopt_pending(&self, writes: Vec<(u64, Vec<u8>)>) -> Result<usize, BackendError> { ... }
    fn adopted_count(&self) -> usize { 0 }
    fn media_section_handle(&self) -> Option<u64> { None }
}
```

前三个方法是必须实现的，其余都有默认实现。

| 方法 | 语义 |
| --- | --- |
| `size_bytes` | 介质总容量。必须与 `DiskConfig.disk_size_bytes` 完全相等 |
| `read_locked` | 按偏移读。`BackendRust` 不会替宿主做范围扩容 |
| `write_locked` | 按偏移写。返回 `Ok(())` 表示介质已接受写入，并承担后续一致性责任 |
| `source_ptr` | 读直通：返回可直读的媒体地址，调用方按租约读完后归还。`None` 表示只能拷贝 |
| `target_ptr` | 写直通：返回可直接写入的媒体地址，微端口在结算 ack 时把载荷拷进去。`None` 表示只能 `stage_write` |
| `cache_busy` | 该介质当前是否有未落盘的缓存。只用于快照展示 |
| `discard_pending` | 应用冷拔或停止同步时调用。介质丢弃未写回的数据，`Drop` 不再等待提交 |
| `adopt_pending` | 系统弹出时接管“已 ack、未提交”的 staging 记录。默认实现按顺序 `write_locked` 并返回条数；网络介质把记录排入自己的 worker 后立即返回 |
| `adopted_count` | 接管缓冲里还没写到后端的记录数。它和 `cache_busy` 相互独立 |
| `media_section_handle` | 介质自己的 section 句柄，用于建盘时把页交给微端口。`None` 表示该盘不能直通；句柄由介质自己创建和维护 |

直通与接管相关的固定约束：

- `source_ptr` / `target_ptr` 返回的地址在整块盘生命周期内不能移动。实现不得在之后重映射或释放那段内存。
- 返回 `Some` 之后的一次调用占一笔租约，直到 `BackendRust` 归还。租约期间不能有提交写覆盖同一段。
- `source_ptr` 与 `target_ptr` 的冲突由 `BackendRust` 用两个计数互相退让处理；介质本身不需要再做这件事。
- `media_section_handle` 返回非 `0` 时，section 的生命周期必须覆盖整块盘，删盘之后才能关闭；`BackendRust` 不创建也不持有这个 section。
- `adopt_pending` 返回 `Err` 时，`BackendRust` 把记录原样放回 staging，并让接管失败；调用方不能删除 target。
- `adopt_pending` 成功后记录已经离开 staging，`BackendRust` 同步扣减 `pending_write_fragments`。

## 4. `SessionConfig`

```rust
pub struct SessionConfig {
    pub heartbeat_interval_ms: u32,
    pub initial_response_queue_capacity: u32,
    pub initial_session_notice_queue_capacity: u32,
}
```

| 字段 | 默认值 | 允许值 | 说明 |
| --- | --- | --- | --- |
| `heartbeat_interval_ms` | `1000` | `> 0` | session 心跳周期 |
| `initial_response_queue_capacity` | `1024` | `> 0` | 初始 response 队列容量 |
| `initial_session_notice_queue_capacity` | `1024` | `> 0` | 初始 session notice 队列容量 |

`BackendContext::open()` 前可以设置；`open()` 后调用 `set_session_config()` 会被忽略并保留旧值。

## 5. `DiskConfig`

```rust
pub struct DiskConfig {
    pub target_id: u32,
    pub sector_size: u32,
    pub disk_size_bytes: u64,
    pub queue_depth: u32,
    pub write_slot_bytes: u32,
    pub read_split_bytes: u32,
    pub read_worker_count: u16,
    pub write_worker_count: u16,
    pub ack_batch_max_ranges: u32,
    pub read_only: bool,
    pub friendly_name: String,
}
```

| 字段 | 默认值 | 允许值 | 说明 |
| --- | --- | --- | --- |
| `target_id` | `255` | `0..=254` 或 `255` | `255` 表示自动分配首个空闲 target |
| `sector_size` | `512` | `> 0` 且按 `512` 对齐 | 逻辑扇区大小 |
| `disk_size_bytes` | `0` | `> 0` 且能整除 `sector_size` | 盘总大小 |
| `queue_depth` | `96` | `> 0` | 队列深度 |
| `write_slot_bytes` | `1048576` | `> 0` | 单写槽字节数 |
| `read_split_bytes` | `0` | `0`，或 `>= sector_size` 且能整除 `sector_size` | 读 SRB 分片大小，`0` 表示不拆 |
| `read_worker_count` | `1` | `> 0` | 读 worker 数 |
| `write_worker_count` | `4` | `> 0` | 写 worker 数 |
| `ack_batch_max_ranges` | `96` | `1..=128` | 单次 ack 最多 range 数 |
| `read_only` | `false` | `true/false` | 是否系统级只读 |
| `friendly_name` | `"Zightch YumeDisk"` | UTF-16 编码后最多 127 个 code unit | Windows 设备管理器/任务管理器使用的友好名称 |

`disk_size_bytes` 必须和 `Media::size_bytes()` 完全相等。

`read_split_bytes` 只影响大于该值的读 SRB：`4096` 会把 1 MiB 读拆成 256 个 4 KiB 读事件。
4 KiB 及以下的负载不要设这个值。

读 worker 默认取 `1`：当前盘以 `INQUIRY.RemovableMedia=TRUE` 暴露，classpnp 会把
I/O 串行化，多读 worker 只会各挂一副 1 格批并增加提交/唤醒争用。实测 4K Q32
随机读在文件盘上 4 worker 为 3.8k–5.1k IOPS，1 worker 为 6.5k–7.2k；直接页
交付的 dense 盘两者持平。写 worker 仍默认取 `4`，写路径的批往返成本在 4 上
比 8 更低。若以后切换到固定介质，需要把 `read_worker_count` 调回多值。
每批槽数由 `AppKernel` 自己按起步值和 AIMD 决定，不靠 worker 数凑满批。

`ack_batch_max_ranges` 的上限来自驱动侧 `YUMEDISK_WRITE_ACK_MAX_RANGES`（`128`），
超过上限的批会被驱动整条拒绝，所以这里建盘前就拦掉。

## 6. `ManagedDiskSnapshot`

```rust
pub struct ManagedDiskSnapshot {
    pub target_id: u32,
    pub disk_size_bytes: u64,
    pub sector_size: u32,
    pub read_only: bool,
    pub cache_busy: bool,
    pub pending_write_fragments: u32,
    pub lifecycle_text: String,
    pub online: bool,
}
```

| 字段 | 说明 |
| --- | --- |
| `target_id` | target 编号 |
| `disk_size_bytes` | 盘总字节数 |
| `sector_size` | 逻辑扇区大小 |
| `read_only` | 是否只读 |
| `cache_busy` | 该介质是否还有未落盘的缓存，取自 `Media::cache_busy()` |
| `pending_write_fragments` | 已进入 staging、提交线程还没拷进介质的写片段数；安全删除会先把它们交给介质接管，应用拔出、失效清理和确认后的退出按 Discard 丢弃 |
| `lifecycle_text` | `creating/init/starting/running/removing/closing/closed/broken/unknown`；`creating` 表示已插入盘表、`AkCreateDisk` 还没返回 |
| `online` | 当前是否处于 `running` |

快照不包含系统设备路径。宿主不应把系统盘可见性当成建盘成功判据。

`cache_busy` 只在介质自己实现了这条能力时有意义。稠密内存盘的 I/O 由微端口直通完成，
不经过介质，`cache_busy` 会一直是 `false`。

`cache_busy` 只能说明介质缓存里此刻还有脏数据。提交线程会在一笔提交期间把介质实例
从 runtime 借出，这段时间快照读到的 `cache_busy` 是 `false`；同时缓存按链路速度持续刷出，
所以稳定传输时脏块只在采样间隙短暂存在。宿主判断“是否还有未写回数据”时，使用
`cache_busy || pending_write_fragments > 0`，不要只轮询 `cache_busy`。

## 7. `BackendContext`

`BackendContext` 是宿主的主入口对象。`Drop` 走进程退出路径：不调用受控 `close()`，只停止接收新写、停信号线程并放弃未提交数据，由进程终止回收。受控关闭只由显式 `close()` 调用。

| 方法 | 返回 | 说明 |
| --- | --- | --- |
| `new()` | `BackendContext` | 创建上下文 |
| `set_session_config()` | `Result<(), BackendError>` | 仅在 `open()` 前有效 |
| `session_config()` | `SessionConfig` | 取当前配置副本 |
| `open()` | `bool` | 打开 session 并启动 response/notice 消费线程 |
| `close()` | `()` | 受控关闭：停消费线程和提交线程，按 Discard 拆除所有盘，再关闭 session。由单一所有者线程调用；第二个调用者等待第一个完成后直接返回。返回前所有盘 worker 已退出、`release_disk_media` 已完成、所有盘/会话句柄已失效；因此返回后宿主可以释放 media 和 related 资源 |
| `query_session_state_text()` | `String` | 文本化 session 状态 |
| `query_component_version_snapshot()` | `ComponentVersionSnapshot` | 查询 `AppKernel` / 驱动（`KMDF`）版本，已格式化为 `a.b.c.d`；`SCSI` 不单独查询 |
| `append_log()` | `()` | 往宿主日志缓冲追加一行 |
| `snapshot_log_lines()` | `Vec<String>` | 当前缓冲日志，最多 256 行 |
| `poll_managed_disk_response()` | `Option<ManagedDiskResponse>` | 取一条盘级 response |
| `poll_managed_disk_event()` | `Option<ManagedDiskEvent>` | 取一条盘级主动事件 |
| `poll_managed_session_notice()` | `Option<ManagedSessionNotice>` | 取一条 session notice |
| `snapshot_managed_disks()` | `Vec<ManagedDiskSnapshot>` | 当前所有管理盘 |
| `query_backend_stats()` | `bool` | 查询统计，失败时写 `out_error_text` |
| `query_debug_snapshot()` | `bool` | 查询 debug 快照 |
| `diagnostic_handle()` | `BackendDiagnosticHandle` | 取一个弱引用、非阻塞的诊断句柄 |
| `find_first_free_target()` | `u32` | 找首个空闲 target，耗尽时返回 `255` |
| `create_managed_disk()` | `bool` | 建盘 |
| `try_create_managed_disk(disk_config, media, out_error_text)` | `Result<u32, Box<dyn Media>>` | 建盘，失败时返还 media |
| `notify_managed_disk_data_changed()` | `bool` | 对单盘同步下发 `data_changed` 通知 |
| `remove_managed_disk()` | `bool` | 删单盘；`Ok(Some)`/`Ok(None)` 都算成功，只有 `Err` 返回 `false` 并写 `out_error_text` |
| `remove_managed_disk_with_media()` | `Result<Option<Box<dyn Media>>, RemoveError>` | 删单盘并返还 media；`Ok(Some)` 本次拆除并交回介质，`Ok(None)` 目标已不存在/已拆除/介质已被接管，按成功 no-op；同样先接管 staging |
| `cold_eject_managed_disk_with_media()` | `Result<Option<Box<dyn Media>>, RemoveError>` | 非安全删除（应用拔出、失效清理、确认后的退出）：丢弃 staging 记录与 media pending cache，不写回远端；三态结果同上 |
| `settle_stop_pending(target_id, attempt, timeout)` | `StopSettleOutcome` | 系统弹出路径的唯一推荐入口：adopt + 带 attempt 回 ack |
| `adopt_managed_disk_staging()` | `Option<AdoptOutcome>` | 低层步骤：只把 staging 记录移交给 media |
| `report_managed_disk_staging_adopted(target_id, status, adopted_count, remaining_count, attempt)` | `bool` | 低层步骤：把接管结果回给正在等 ack 的驱动，`attempt` 来自事件 |

### 7.1 删除结果与媒体争用

`remove_managed_disk_with_media()` 与 `cold_eject_managed_disk_with_media()` 返回
`Result<Option<Box<dyn Media>>, RemoveError>`，三种结果必须分开处理：

| 结果 | 含义 | 调用方处理 |
| --- | --- | --- |
| `Ok(Some(media))` | 本次调用完成了拆除，并交回介质 | 在盘锁外析构，或用它继续写回/停泊 |
| `Ok(None)` | 目标已经不存在、已经被别的调用者拆掉，或介质已经被接管走 | 按成功/no-op 处理，不能报错 |
| `Err(RemoveError)` | 会话未打开/正在关闭、盘正在创建、handle 未就绪，或 `AkRemoveDisk` 返回了非 `NOT_FOUND` 的失败（典型是 `DEVICE_BUSY`） | 映射为用户可见错误；`DEVICE_BUSY` 可按进行中重试 |

`AkRemoveDisk` 的成功契约是“返回即句柄已 retire”。`AK_STATUS_NOT_FOUND` 表示句柄已被
并发 sweep/close 先一步 retire，`BackendRust` 会按“已移除”继续完成本地 media/staging
收口，不会返回 `Err`。`DEVICE_BUSY` 表示拆除权在另一个调用者手里，保留 handle 并允许
上层重试。宿主侧不应再按句柄数值判断有效性；handle 是 opaque id，不是指针。

`RemoveError::as_code()` 的稳定文本：

| 枚举 | `as_code()` |
| --- | --- |
| `SessionNotOpen` | `session-not-open` |
| `SessionClosing` | `session-closing` |
| `DiskCreating` | `disk-creating` |
| `DiskHandleNotReady` | `disk-handle-not-ready` |
| `RemoveFailed(status)` | `remove-failed(0x...)` |

媒体争用规则：拆除/释放路径会**无限等待**在途媒体拷贝（`media_copy_active`）和
直写目标（`direct_writes`）归还，没有超时，也不会因为等不到而返回 `Ok(None)`。
等待之后介质实例仍为空，才按“已经不存在”返回 `Ok(None)`。读租约、提交和
staging backlog 的等待仍各自保留原有预算。

### 7.2 盘级事件与系统弹出

- `BackendRust` 为每个盘向 `AppKernel` 提供全套 `AK_DISK_OPS`：读拷贝、写槽缓冲、暂存写、
  写终态（`write_event_finished`）、读直通、写直通、盘级事件。
- 盘级事件回调已经和 `AppKernel` 的 per-disk `event slot` 接通，用来保证
  `AppKernel -> BackendRust` 的盘级事件入口不分叉。
- `ManagedDiskEvent` 同时带 `flags` 和 `attempt`。`attempt` 就是驱动事件 `Flags` 里的
  接管编号；宿主回 ack 时必须原样传回，不能自己生成或递增。
- 当前 `ManagedDiskEventType` 有两种有效事件：
  - `DeviceRemoved`：系统移除了该 target 的设备，`attempt` 为 `0`。
  - `StopPending`（宿主枚举名；线协议 `StopRequest`）：系统弹出已经排空在途写。BackendRust 内置 `on_event` 同步接管 staging，AppKernel 在回调返回后按结果回 `StopResponse`；宿主只做本地状态收尾，不再调用 `settle_stop_pending()`。

系统弹出路径固定为：

1. `AppKernel` 在事件线程调用内置 `on_event`；BackendRust 在该回调里用事件里的
   `attempt` 调用内部的 `take_managed_disk_staging`（预算 `STOP_ADOPT_TIMEOUT`）完成
   staging 所有权转移，并把可能阻塞的 `adopt_pending` 刷盘放到独立线程。回调返回
   `Handled` 时 AppKernel 回成功 `StopResponse`，返回 `Failed` 时回失败状态。
2. 宿主自己轮询 `ManagedDiskEvent` 时不需要再调用 `settle_stop_pending()`：内置回调
   已经取走记录，重复调用只会得到 `Rejected`。该 API 仅保留给不使用内置 `on_event`
   的宿主，语义仍是 adopt + report；阻塞的 `adopt_pending` 刷盘在应答之后执行。
3. 返回 `StopSettleOutcome::Adopted { accepted, remaining }`：两个字段都是**回应答
   时刻的采样**，不是写回结束后的结果。`accepted` 是这一刻已经交给 media 的片段数，
   `remaining` 是这一刻还没写完的条数；应答路径在 media 执行 `adopt_pending` 之前就
   上报 `moved_fragments`，所以两者通常都等于接管到的片段数。应答后刷盘失败只记
   日志、不能回退已经发出的成功应答，因此这两个字段只用于诊断，不能当作写回成功的
   确认。staging 计数同步扣减；宿主可继续释放 target，网络盘按自己的策略进入同步。
4. 返回 `StopSettleOutcome::Rejected`：接管失败，记录原样放回 staging，target 保留，
   调用方不得删除 target。`settle_stop_pending` 会尝试用非零 status 回应答；即使应答
   没有送到，目标仍然是保留设备。
5. 返回 `StopSettleOutcome::AckLost`：记录已经在 media 里，但应答没有送到驱动。宿主必须
   释放 target 并停用该盘：网络盘把介质保留在 runtime 上进入 `Syncing`，其它盘进入
   `Invalid`。不要重试旧 attempt；驱动已经丢弃该等待窗口。

`settle_stop_pending` 在等待 `media_readers` 归零和提交线程归还介质实例时使用同一段
超时预算。超时按接管失败处理。

只有在宿主已经拿到 `AdoptOutcome` 或需要单独重放某个步骤时，才使用低层接口
`adopt_managed_disk_staging()` 与 `report_managed_disk_staging_adopted()`。后者必须显式
传入事件里的 `attempt`；两者分开调用时，宿主自己保证 adopt 与 ack 仍落在驱动 3 秒预算内。

### 7.3 `notify_managed_disk_data_changed()`

```rust
pub fn notify_managed_disk_data_changed(
    &self,
    target_id: u32,
    out_error_text: Option<&mut String>,
) -> bool
```

固定语义：

- 这是一条应用→驱动的 per-disk 显式通知，只表达“该盘底层内容已被别处改动”。
- `BackendRust` 只负责把目标盘解析到现有 runtime / `AK_DISK*`，再同步下发给 `AppKernel`。
- 当前版本只支持单盘 `data_changed`，不承载 `smid`、共享组、sibling 集合或批量 fanout。
- `write_event_finished` 已在每个盘的 `AK_DISK_OPS` 中接通：成功时把该 `EventId` 的 commit 交给提交线程，失败/取消时丢弃 staging。它不会隐式调用这条 API。

入口约束：

- `BackendContext` session 必须已打开。
- `target_id` 必须仍存在于当前 `BackendRust` 管理盘集合内。
- 目标盘必须已有有效 `AK_DISK*` 句柄。
- 目标盘当前生命周期必须是 `running`。

失败返回：

- 返回 `false`，并可通过 `out_error_text` 取得当前错误文本。
- 当前实现已使用的错误文本包括：
  - `session-not-open`
  - `target-not-found`
  - `disk-handle-not-ready`
  - `disk-not-running(<lifecycle>)`
  - `query-disk-state-failed(0xXXXXXXXX)`
  - `notify-data-changed-failed(0xXXXXXXXX)`

影响范围说明：

- 这条调用成功或失败，都不会回滚当前盘已经 committed 的写。
- 这条调用也不会修改 `BackendRust` 内部 staged write、共享组关系或额外事件队列。
- 是否需要把一次写入 fanout 到其他盘，由更上层宿主自己决定。

## 8. 诊断快照

`BackendContext::diagnostic_handle()` 返回 `BackendDiagnosticHandle`，供 `yddr` 的宿主快照提供方
从别的线程查询，例如 `windows/yddr/product`。

固定语义：

- 句柄只持 `Weak`，不会让 `BackendContext`、session 或盘 runtime 活下来。
- `BackendDiagnosticHandle::try_snapshot()` 不阻塞：每一步都用 `try_lock`，抢不到锁就把对应的
  `*_available` 位置 `false`，其他字段保持 `0`。
- `BackendContext` 已经析构时返回默认快照（全部 `false` / `0`）。
- `BackendDiagnosticHandle::try_worst_disk_wait_state()` 返回当前等待时间最长的盘级
  WaitStage（`ManagedDiskWaitSnapshot`）；只做 `try_lock`，盘表或 runtime 忙时返回 `None`。
  它只用于 YDDR 的预算诊断，不驱动恢复。
- 快照只放计数、状态码和可用位，不放盘标识、路径、载荷等用户数据。

`BackendDiagnosticSnapshot` 的主要字段：

| 字段 | 说明 |
| --- | --- |
| `captured_micros` | 快照采集时刻，微秒 |
| `session_available` / `session_open` / `session_state` / `session_id` | session 状态 |
| `heartbeat_running` / `transport_ready` / `session_last_error` | session 运行位与最近错误 |
| `open_state_available` / `open_succeeded` / `open_status` / `open_win32_error` | 最近一次 `open()` 的结果 |
| `stop_requested` | 是否已请求停止 |
| `response_queue_available` / `response_queue_depth` | response 队列 |
| `event_queue_available` / `event_queue_depth` | 盘级事件队列 |
| `session_notice_queue_available` / `session_notice_queue_depth` | session notice 队列 |
| `disk_map_available` / `disk_map_count` | 盘表规模 |
| `disk_runtime_available_count` / `disk_runtime_unavailable_count` / `disk_running_count` | 盘 runtime 状态分布 |
| `appkernel_stats_available` 加七个 `u64` 计数 | `AK_SESSION_STATS` 的原值 |

把 `*_available` 的 `false` 当成“这次没取到”，不要当成 `0`。

## 10. 推荐调用流程

1. 创建 `BackendContext`
2. 可选：`set_session_config()`
3. `open()`
4. 创建具体 `Media`
5. 组装 `DiskConfig`
6. `create_managed_disk()` 或 `try_create_managed_disk()`
7. 通过 `poll_managed_disk_response()` / `poll_managed_disk_event()` / `poll_managed_session_notice()` 持续消费当前公开事件面
8. 收到 `StopPending` 时只做本地状态收尾：内置 `on_event` 已经接管 staging 并由 AppKernel 回 `StopResponse`，宿主不再调用 `settle_stop_pending()`，按普通删盘路径释放 target 和介质
9. 通过 `snapshot_managed_disks()` 读取 target/lifecycle/online
10. 如需通知某块已存在盘“底层内容已被别处改动”，调用 `notify_managed_disk_data_changed()`
11. 执行宿主侧业务
12. `remove_managed_disk()` 或 `remove_managed_disk_with_media()`；按 `Ok(Some)` / `Ok(None)` / `Err` 分别处理
13. `close()`

## 11. 错误模型

`BackendError` 当前为一组错误码文本，`as_code()` 给出同名字符串。删除入口单独返回
`RemoveError`（见 7.1），它的 `as_code()` 同样是稳定文本；`RemoveFailed` 携带
`AkRemoveDisk` 的十六进制状态。

| 枚举 | `as_code()` | 说明 |
| --- | --- | --- |
| `InvalidHeartbeatIntervalMs` | `invalid-heartbeat-interval-ms` | 心跳配置非法 |
| `InvalidInitialResponseQueueCapacity` | `invalid-initial-response-queue-capacity` | 初始 response 队列容量非法 |
| `InvalidInitialSessionNoticeQueueCapacity` | `invalid-initial-session-notice-queue-capacity` | 初始 session notice 队列容量非法 |
| `InvalidTargetId` | `invalid-target-id` | target 非法 |
| `InvalidSectorSize` | `invalid-sector-size` | 扇区大小非法 |
| `InvalidDiskSizeBytes` | `invalid-disk-size-bytes` | 盘大小非法 |
| `InvalidQueueDepth` | `invalid-queue-depth` | 队列深度非法 |
| `InvalidWriteSlotBytes` | `invalid-write-slot-bytes` | 写槽大小非法 |
| `InvalidReadSplitBytes` | `invalid-read-split-bytes` | 读分片大小非法 |
| `InvalidReadWorkerCount` | `invalid-read-worker-count` | 读 worker 数非法 |
| `InvalidWriteWorkerCount` | `invalid-write-worker-count` | 写 worker 数非法 |
| `InvalidAckBatchMaxRanges` | `invalid-ack-batch-max-ranges` | ack range 数非法或超过 `128` |
| `InvalidMediaInstance` | `invalid-media-instance` | 介质实例为空 |
| `MediaSizeMismatch` | `media-size-mismatch` | 介质大小不匹配 |
| `SessionNotOpen` | `session-not-open` | session 未打开 |
| `TargetAlreadyExists` | `target-already-exists` | target 已存在 |
| `TargetNotFound` | `target-not-found` | target 不存在 |
| `NoFreeTarget` | `no-free-target` | 无空闲 target |
| `InvalidParameter` | `invalid-parameter` | 一般参数非法 |

`AppKernel` 侧返回的状态码不包装成 `BackendError`，而是以十六进制文本写进
`out_error_text`（例如 `0xC00000BB`）。

## 12. 常见接入坑

- `size_bytes()` 和 `DiskConfig.disk_size_bytes` 不一致会直接建盘失败。
- `target_id == 255` 只在当前 `BackendContext` 内自动找空位，不扫描系统全局。
- `read_only = true` 是对上层系统暴露的只读盘，不只是 UI 标记。
- 建盘成功不代表宿主需要等待系统设备路径；当前 SDK 不提供这类路径。
- 如果宿主直接校验内存介质，应允许 staged write 到最终 commit 之间存在短暂窗口。
- 走 `write_target` 直写的 fragment 在 ack 结算时已经进媒体，`write_event_finished` 的失败终态之后没有暂存记录可回退。
- 稠密内存盘启动直通后，该盘的 I/O 统计与 `cache_busy` 接近 0，不是丢数。
- `notify_managed_disk_data_changed()` 只接单盘目标，不提供共享组或 sibling 批量语义。
- 收到 `StopRequest`（宿主枚举 `StopPending`）后，内置 `on_event` 回调会用事件里的 `attempt` 接管 staging，AppKernel 在回调返回后回 `StopResponse`；宿主只做本地状态收尾，不再调用 `settle_stop_pending()`。旧 attempt 的应答会被驱动以 `STATUS_INVALID_PARAMETER` 拒绝，不要重试。
- 诊断句柄的 `*_available == false` 表示这次没抢到锁，不是零值。
