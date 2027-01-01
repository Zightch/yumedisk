# ByteIO 绑定与组件接入

ByteIO 是 YumeDisk 的公共字节访问契约：有限、逻辑连续、按字节随机寻址，容量是属性，操作只有 `read_at`、`write_at`、`fill_range`、`flush`。它不含游标、扇区、切片、`close`、`resize`、修复或资源释放入口。

项目内 SDK 位于 [`byteio/`](../../byteio/)，直接随源码使用。ByteIO 没有独立发行包或通用插件入口。各组件负责实例创建、配置与销毁：例如 img 插件通过 `open` 返回带有 ByteIO 的镜像实例，Cache 通过 `yumedisk_cache_create` 接收下层 ByteIO 和配置，再用 `yumedisk_cache_byteio` 提供缓存后的访问。对外提供接入能力的组件随自己的 SDK 携带所需依赖。

规范、绑定与回归入口：

- 行为规范：[`byteio/SPEC.md`](../../byteio/SPEC.md)
- 公共 C 头与 ABI 1 布局：[`byteio/include/byteio.h`](../../byteio/include/byteio.h)
- Rust crate：[`byteio/rust/`](../../byteio/rust/Cargo.toml)
- Go module：[`byteio/byteio.go`](../../byteio/byteio.go)（module `yumedisk/byteio`，依赖公开模块 `github.com/ebitengine/purego`，不使用 cgo）
- C / Rust / Go 测试提供者与消费者：[`byteio/tests/`](../../byteio/tests/component.h)

## 1. ABI 1 与语言绑定

ABI 1 的 64 位 `struct byteio` 固定为 56 字节：`abi_version`、`struct_size`、`context`、`size_bytes`、`read_at`、`write_at`、`fill_range`、`flush`。`size_bytes` 是容量属性，不是额外操作；修改容量的组件操作必须停止旧访问、释放旧 ByteIO，再返回新容量的 ByteIO。版本校验先于任何回调：`abi_version == 1`、`struct_size == sizeof(byteio)`、四个回调非空、对象指针非空；失败返回 `BYTEIO_STATUS_INVALID_ARGUMENT`，不调用提供者。范围检查使用 `offset <= size_bytes` 且 `length <= size_bytes - offset`，不做会溢出的加法；零长度请求（包括只读对象上的零长度写/填充）在范围内返回 `OK`；非零长度空缓冲区返回 `INVALID_ARGUMENT`；只读对象上的非零写/填充返回 `READ_ONLY`。短读写、部分失败或注入错误不得报告 `OK`。

| 绑定 | 公开入口 | 所有权与有效期 | 并发与停止 |
| --- | --- | --- | --- |
| C（`include/byteio.h`） | `byteio_is_valid`、`byteio_check_range`（返回状态）、`byteio_range_valid`（返回布尔值）、`byteio_read_at`、`byteio_write_at`、`byteio_fill_range`、`byteio_flush` | 内联函数不分配、不持有资源；描述符由提供者拥有。复制 `byteio` 字段不延长实例或模块寿命 | 每个调用先做头部/范围/零长度/空指针检查；提供者负责同一对象的线性化并发 |
| Rust（`byteio` crate，`rust/`） | `ByteIo` trait、`Status`、`validate_range`、`RangeLock`、`fill_chunks`、`RawByteIo`、`ImportedByteIo::from_raw` / `copy_from`、`export_byteio`、`release_byteio` | `ByteIo` 只在 Rust 内使用；`from_raw` 借用描述符，`copy_from` 复制描述符，均不拥有底层实例；`export_byteio` 返回由提供者组件入口释放的指针；导出回调用 `catch_unwind` 阻止 panic 越过 ABI | 提供者须满足 `ByteIo: Send + Sync`，显式实现 `fill_range`，拆分操作时保护整个请求。`release_byteio` 不等待并发调用，调用方先停止新调用并等待在途调用 |
| Go（module `yumedisk/byteio`，`byteio/go.mod`） | `ByteIO` interface、`ABI_VERSION`、`Supported`、`FromC`、`Export`、`Free`、`StatusOf`、`Error`、`Status` | `FromC` 校验描述符后返回借用视图；`Export` 使用原生内存描述符与进程内整数句柄注册表，不把 Go 对象指针写入 `context`；调用方先停止访问并排空调用；`Free` 删除句柄，等待本实例已登记的回调退出后释放原生内存 | Go interface 只在 Go 内使用；GC 期间用 `runtime.KeepAlive` 保持缓冲与描述符存活。`Supported()` 仅在 64 位布局可交换外部描述符时为真；32 位构建仍可使用 Go 内 `ByteIO`，`FromC`/`Export` 返回 `UNSUPPORTED` |

所有语言的函数表调用都只交换描述符与四个操作。提供者不得在返回后保留调用方非零长度缓冲区指针；调用方不得在调用期间移动或回收缓冲区。提供者必须让同一对象支持并发调用并给出线性化保证；跨多个操作的一致性由调用方加锁或使用单个范围操作表达。

### `flush` 能确认什么

`flush` 只覆盖调用前同一对象上已成功返回的写/填充；与 `flush` 并发的写可位于其前或后。返回 `OK` 只表示提供者声明的那个边界已完成：

| 提供者 | `flush` 返回 `OK` 的边界 |
| --- | --- |
| 易失内存（测试提供者、内存 Media） | 此前写入对同一对象可见；不承诺进程退出或掉电后保留 |
| RAW 文件 / `fileByteIO` | 映射写回与文件句柄同步（`fsync`/`FlushFileBuffers`）完成；任一步失败返回 `IO_ERROR` |
| img 插件 | 插件把此前写入的可写底层文件提交到持久介质并完成持久化屏障；只刷新用户态缓冲不满足契约 |
| Cache | 先排空本层脏块到下层并等待完成，再调用下层 `flush`；两者都成功才返回 `OK`。下层 `UNSUPPORTED` 或失败不得被本地排空掩盖 |
| 网络逻辑会话 `DiskSession` | ZYDN 数据面没有持久化屏障，`flush` 返回 `UNSUPPORTED`（闭环后返回 `INVALID_STATE`）；不得把本地下发完成或服务端响应当作远端落盘 |
| Storer `storage.Store` 的内存区域 | Region 路径的 `Flush` 返回成功（内存不落盘）；普通文件与插件 ByteIO 透传下层 `flush` 错误。后端 `Prepared.Close` 另行同步并返回失败 |

`flush` 失败必须传播；失败不默认承诺回滚已修改字节。成功写入或填充对同一对象后续无竞争读取可见，但不等于跨对象事务或掉电原子性。

## 2. 组件入口与提供方向

ByteIO 描述符没有 `close`。创建、启动、停止和销毁属于各提供者的组件入口；下表列输入输出、所有权和停止顺序。`flush` 的边界见上一节。

| 组件 | 输入 / 输出 | 创建、释放与有效期 | 并发与停止顺序 | 错误与边界 |
| --- | --- | --- | --- | --- |
| img SDK（`mkfs/include/img/`，ABI 2） | 输入 `img_open_request`（UTF-8 路径、打开标志、扇区大小、新建容量）与 `img_open_result*`；输出 `img_instance`，其中 `io` 是嵌入的标准 `byteio`，`io.size_bytes` 是唯一公开容量 | `yumedisk_img_plugin_entry()` → `open()` 创建；管理操作为 `img_instance_resize`、`img_instance_image_state`、`img_instance_close`。实例、插件内部分配和模块保活由插件/加载器持有；`open` 失败不返回有效实例；`img_instance_close` 释放插件上下文与句柄，加载器随后卸载模块（`OtherFmtFileMedia` 与 `server` 的模块引用在 `close` 后释放） | 提供者负责嵌入 ByteIO 的实例级并发；`resize` 与 `close` 前调用方停止所有字节访问并等待在途调用；`resize` 成功后刷新整个 `byteio` 描述符（上下文/回调可更换），旧副本不得继续使用；描述符复制不续命 | 字节路径返回 `byteio_status` 精确状态；`img_status`/`mkfs_status` 仅在边界显式转换。`READ_ONLY` 打开写/填返回 `READ_ONLY`、`resize` 拒绝；`SAFE_REPAIR` 仅显式授权可写时写盘 |
| AppKernel（`windows/AppKernel`，0.1.2.3，Windows x64） | `AkOpen` 打开会话；`AkCreateDisk(params, AK_DISK_OPS, disk_ctx)` 创建盘；`AK_DISK_OPS` 提供 `read_bytes`/`stage_write`/写槽缓冲/`on_event`/`write_event_finished` 及可选 `read_source`/`release_read_sources`、`write_target`/`release_write_targets`；Page 模式使用 `PageDelivery=1` 与 `MediaSection` 非零句柄，无数据面 worker | AppKernel 不持有介质或暂存，只持有会话/盘句柄与运行时；`disk_ctx`、介质和暂存必须存活到 `AkRemoveDisk` 返回（或 `AkClose` 返回）；句柄是 32 位 id，失效后返回 `NOT_FOUND`；先 `AkRemoveDisk` 再 `AkClose` | 回调可从多线程进入（读/写 worker、事件线程）；宿主负责回调同步和介质并发。`AkRemoveDisk` 停止并 join worker、关闭回调闸门并等待已登记回调；`AkClose` 同步等待盘 worker 退出 | 参数/模式/版本错误在入口返回 `AK_STATUS`；`SCSI` 版本不匹配建盘失败；写事件在 `write_event_finished` 给出最终状态；AppKernel 不直接消费 ByteIO，由 BackendRust 通过 `read_bytes`/`stage_write` 或 Page Section 桥接 |
| BackendRust（`windows/BackendRust`，crate `backend_rust`） | `Session::open(SessionConfig)`；`Session::create_disk(DiskParams, DiskAccess, Arc<dyn DiskCallbacks>)` 输出 `Disk`；`DiskAccess::Slot(Arc<dyn ByteIo>)` 或 `DiskAccess::Page(Section{handle,size_bytes})` 互斥；`Disk::remove(RemovePolicy)` 输出是否完成拆除 | 会话拥有盘表与暂存，盘在建盘时取得访问能力和独立回调；应用保留并拥有 `Media`/ByteIO 提供者。访问资源始终由应用持有；`create_disk` 失败后由应用自行回收或重试，`remove` 成功也不返回 Media。Media 必须让 ByteIO、回调指针与 Page 映射保持到 `remove` 返回（以及应用完成接管写回/丢弃之前） | Slot 调用 ByteIO 四操作，Page 只把 Section 交给驱动；回调在生成和提交线程并发调用，提供者需满足 ByteIO `Send + Sync`。`remove` 先停止新访问、等待在途读拷贝/租约/直写归零并按 `Adopt`/`Discard` 处理暂存；`Session::close` 逐盘按 `Discard` 收尾并 join 提交线程；`Drop` 是进程退出路径，不调用 `AkClose` | 建盘错误含 `InvalidConfig`、`MediaSizeMismatch`、`DeviceIdInUse`、`NoFreeDeviceId`、`AppKernel(status)`、`SessionClosing`；`RemoveError` 含 `SessionClosing`、`DiskCreating`、`RemoveFailed(status)`。介质 I/O 失败映射到 AK 状态；`Adopt` 的 `adopt_pending`/Page `flush_page` 失败保留记录可重试；`Discard` 丢弃暂存并调用 `discard_pending` |
| 客户端 Cache（`cache` crate 与 `cache/include/yumedisk_cache.h`） | Rust：`Cache::new(CacheConfig, R)` 接收下层 `ByteIo`，`Cache::byteio() -> Arc<dyn ByteIo>`；C：`yumedisk_cache_config_default`、`yumedisk_cache_create(lower, config, out)`、`yumedisk_cache_byteio`、`yumedisk_cache_flush(instance, timeout_ms)`、`yumedisk_cache_is_dirty`、`yumedisk_cache_stop`、`yumedisk_cache_destroy` | 下层 ByteIO 描述符被复制，但底层提供者必须活到 Cache 销毁；Cache 拥有 worker、resident 与 flush 队列。C 入口用整数 token 注册表，失效/未知句柄返回 `INVALID_STATE`（`is_dirty` 返回负状态） | 允许同一 Cache ByteIO 并发读写；内部用锁与 I/O 许可串行化。停止顺序：停止新写 → 排空（`flush_all`/`yumedisk_cache_flush`，C 超时上限 60s；ByteIO `flush` 内置 5s 排空后透传下层）→ 等待在途访问 → `stop()`/`yumedisk_cache_stop` → 释放 ByteIO 与实例 → 销毁下层；停止后 ByteIO 返回 `INVALID_STATE`；`Drop` 不保证刷空，后端阻塞时需宿主推动退出 | `write_at` 成功只表示本地缓存已接受，不代表远端确认；`read_at` 范围错误映射 `OUT_OF_RANGE`，后端错误透传，停止 `INVALID_STATE`，其余 `IO_ERROR`。`flush` 先排空脏块再调用下层 `flush`，下层 `UNSUPPORTED`/失败原样返回 |
| 网络逻辑会话（`network-core` `DiskSession`） | `NetworkRuntime::open_session(request)` 输出 `DiskSession`（身份、metadata、compact 版本、状态、读写、`close`、诊断）；`DiskSession::byteio() -> Arc<dyn ByteIo>` 提供标准 ByteIO | 会话身份由运行时登记；`metadata.disk_size_bytes` 是容量，`metadata.read_only` 约束写；`close()` 幂等，停止数据面、唤醒等待、解除绑定、摘除逻辑会话并清理 wire 会话，预算内发送关闭通知；连接和端点由运行时管理 | 读写可并发；数据面拆片并保持整笔结果；同一会话的控制事务串行。自动重连会话读可等待新绑定重试，已发出的写不自动重发；关闭唤醒所有等待并失败返回。`byteio()` 返回的句柄不延长会话寿命，应用在关闭/释放会话前停止使用 | 只读会话写/填返回 `READ_ONLY`；关闭/终态返回 `INVALID_STATE`；范围错误 `OUT_OF_RANGE`；协议/传输/取消/其他错误映射 `IO_ERROR`（`InvalidArgument` 映射 `INVALID_ARGUMENT`）。`flush` 在活跃状态返回 `UNSUPPORTED`，关闭/终态返回 `INVALID_STATE` |
| Storer（`server/internal/backend`、`storage`、`imgplugin`） | `backend.Prepare`/`PrepareWithOptions(cfg, opts)` 输出 `*Prepared`：`Access` 只含 `Region []byte`（RAM 或成功 RAW mmap）或 `IO byteio.ByteIO`（普通 RAW 文件或 img 插件）之一，加容量/权限/格式/路径/mmap 字段；`storage.NewStore(Access)` 输出门控访问层；`NewRoleRuntime` 先准备后端再启动网络 | `Prepared` 唯一持有底层资源（内存/映射/文件/插件实例与模块引用）；`Store` 只借用 `Access`，由网络侧持有并先关闭。停止顺序：停止接收新请求 → 结束会话与在途访问 → 停止后台通知任务 → 排空 `ioGate` → `Store.Close` → `Prepared.Close`（先 `Sync` 再 `closeFn`：同步映射、解映射/关文件或 `flush` 插件 ByteIO 后关闭实例并释放模块引用） | Go `ByteIO` 与 Region 访问由 `Store` 的读写门控保护；读并行、写与关闭互斥；关闭等待在途回调，关闭后返回 `ErrIOFailed`。插件调用不可中断，等待在途回调返回后才卸载模块；重复关闭不重复释放 | RAM/映射内存区域不落盘，`Store.Flush` 返回成功；普通文件 ByteIO 同步失败映射 `ErrIOFailed`；插件 ByteIO 状态映射 `ErrOutOfRange`（`INVALID_ARGUMENT`/`OUT_OF_RANGE` 及预检）、`ErrReadOnly`、`ErrIOFailed`（其余）。`Prepared.Close` 合并且返回同步与关闭错误，即使同步失败也继续释放。插件只支持 `linux/amd64`、`linux/arm64`、`windows/amd64`；32 位 ARM 为 raw/内存 stub |
| `mkfs`（`mkfs/include/mkfs/` 与 `examples/minimal-format/`） | 输入：调用方持有的可写整盘 `byteio*`、`mkfs_format_request`（文件系统、分区表、扇区大小、对齐）或独立组件请求；输出：`mkfs_format_outcome`（布局、文件系统结果、`failed_step`）或分区/格式化结果；分区组件输出借用的有界分区 `mkfs_partition_io.io` | 调用方拥有整盘 ByteIO 和不可变计划句柄（`mkfs_partition_plan_prepare`/`destroy`）；`mkfs_format_disk(_with_plan)` 不关闭、不调整容量；`mkfs_partition_open(_planned)` 借用整盘并创建 `mkfs_partition_io`，`mkfs_partition_close` 释放映射上下文并清空视图；`mkfs_filesystem_format` 只借用分区 ByteIO，不 flush/close/resize | 整盘与分区访问由调用方串行使用，格式化过程不在分区写入期间并发修改整盘；固定顺序为规划→校验→打开分区→格式化分区→关闭分区→写分区表→整盘 `flush`。任何一步失败通过 `failed_step` 报告；失败不默认回滚已写内容 | `mkfs_status` 独立于 `img_status`，在边界用 `mkfs_status_from_byteio` 显式转换：`INVALID_ARGUMENT`/`OUT_OF_RANGE` → `INVALID_ARGUMENT`，`READ_ONLY`/`UNSUPPORTED` → `UNSUPPORTED`，`INVALID_STATE` → `ABORTED`，其余 → `IO_ERROR`。只读/范围/短写/flush 错误传播；只有整盘 `flush` 成功才报告成功，不宣称跨掉电恢复 |

## 3. 跨语言示例

[`byteio/examples/`](../../byteio/examples/) 包含一个 [C 宿主](../../byteio/examples/host.c)和三份内存示例：[C](../../byteio/examples/memory.c)、[Rust](../../byteio/examples/memory.rs)、[Go](../../byteio/examples/go/memory.go)。每份示例同时实现提供者与消费者。在仓库根目录运行：

```bash
bash byteio/examples/run_matrix.sh
```

宿主从提供者库调用 `demo_create`，向消费者库的 `demo_use` 借出描述符，返回后由提供者 `demo_destroy`。每次启动只验证一对语言，依次打印九行 `PASS`。`demo_*` 是本示例的组件入口，不属于 ByteIO ABI。示例演示 64 字节内存的写入、非零填充、同步、读回、零长度与越界；进程存续期间不卸载 Go 动态库。

完整回归运行 [`bash byteio/tests/run_matrix.sh`](../../byteio/tests/run_matrix.sh)。它用独立消费者加载测试提供者，覆盖只读、失败注入、非法 ABI、并发与释放顺序。

## 4. 源码依赖与工具链

- C：将 `byteio/include/` 加入头文件搜索路径，使用 `#include <byteio.h>`。开发镜像插件时直接使用 [img SDK](./sdks.md#img-sdk) 内的 `include/img/` 和 `docs/SPEC.md`。
- Rust：通过 Cargo 路径依赖引用 `byteio/rust/`，例如 [Cache](../../cache/Cargo.toml) 使用 `byteio = { path = "../byteio/rust" }`。
- Go：导入 `yumedisk/byteio`，例如 [server](../../server/go.mod) 使用 `replace yumedisk/byteio => ../byteio`。

示例脚本在临时目录构建动态库，直接使用仓库内的绑定。Windows x64 使用 Git Bash + MinGW-w64，Linux x86_64 使用 Bash + GCC，另需支持 edition 2024 的 Rust 和 Go 1.25.1+。Go 导出示例库需要 cgo，绑定自身使用 purego。首次运行需能下载 [`byteio/go.mod`](../../byteio/go.mod) 声明的模块或已准备模块缓存。

## 5. 三种调用方式与构造参数

- **跨语言函数表互调**：`struct byteio` 的四个回调是唯一跨语言 ABI。消费者只验证描述符头部与范围，再按偏移和长度调用回调；不读取提供者私有字段，不解释 `context`。
- **动态加载入口**：`yumedisk_img_plugin_entry()`、`yumedisk_cache_*` C 函数和示例 `demo_create` / `demo_destroy` 都有各自的符号、结构大小和参数校验。加载器先校验版本和结构大小再调用入口；入口失败不保留半开句柄。
- **插件自动发现**：`yumedisk-mkfs`、`windows/img-host`、`server/internal/imgplugin` 只按可执行文件同目录的 `yumedisk-img.<format>.dll/.so` 命名扫描和扩展名匹配；发现插件不等于能推断打开方式。构造镜像必须提供 `img_open_request` 的路径、`OPEN_EXISTING`/`ALLOW_CREATE`/`MUST_CREATE`、只读与 `SAFE_REPAIR` 授权、扇区大小和容量；构造 Cache 必须提供配置与下层 ByteIO；构造网络会话必须提供服务器地址、领盘凭据、逻辑会话身份、重连策略与编解码端口。ByteIO 函数表没有这些字段，规范也不为它增加字段。

组件的创建、停止、所有权与 `resize`/`close` 等管理操作留在组件入口；只有 `read_at`、`write_at`、`fill_range`、`flush` 与 `size_bytes` 属于 ByteIO。ByteIO 描述符、img 插件结构、Cache C 入口和 AppKernel 回调都是进程内接口；客户端/服务端之间的 `ReadAt`/`WriteAt`/`SessionDescribe` 等消息及帧格式属于线协议，定义在 [`docs/protocols/network/`](../protocols/network/README.md)，两者不互相承载布局。
