# 架构总览：App-owned 与 ByteIO

YumeDisk 有两条可以分别使用的架构主线。**App-owned** 规定谁持有磁盘资源、谁维持资源有效以及谁负责接管和释放；**ByteIO** 规定组件之间如何访问一段逻辑连续、按字节寻址的空间。应用可以把 ByteIO 交给 App-owned 路径挂成 Windows 磁盘，工具也可以完全不经过 Media、AppKernel 或驱动，直接消费 ByteIO。

行为契约以根目录 [ByteIO 规范](../../byteio/SPEC.md) 和公共头 [byteio.h](../../byteio/include/byteio.h) 为唯一来源；组件入口和宿主分工由各自文档定义。

## 1. 资源归属、访问方向与生命周期

```text
应用进程（App-owned）
  应用持有 Media（单盘资源）
    与 Disk（BackendRust 盘对象）
         │
         │ attach_media(media)
         │   提供方向：Media ──► DiskAccess（二选一）+ 独立 DiskCallbacks
         ▼
  BackendRust
    Slot：消费 ByteIO 的 read_at / write_at / fill_range / flush
    Page：消费 Windows Section 句柄（handle + size_bytes），由微端口直接访问
    回调：cache_busy / adopt_pending / adopted_count / discard_pending /
          source_ptr / target_ptr / flush_page（可选能力）
         │
         ▼
  AppKernel ──► YumeDiskKMDF ──► YumeDiskSCSI ──► Windows 存储栈

提供方向（箭头左侧持有资源，向右提供访问能力）
  会话（DiskSession）──► Cache ──► BackendRust
  整盘镜像（img 插件 / RAW / RAM）──► 分区 ByteIO ──► 格式化器
  服务端后端（RAM / RAW 文件 / mmap / img 插件）──► storage.Store ──► 逻辑会话

Page 的另一条实现（不共享平台句柄 ABI）
  Storer Prepared ──► 有界内存区域（RAM / RAW mmap）或标准 Go ByteIO（普通文件 / 插件）
```

- **应用持有 Media 和 Disk。** `windows/host-media` 中的 `Media` 组合 `ByteIo + DiskCallbacks`，代表一块盘的资源与生命周期，由应用创建和保存。`Session::create_disk` 接收互斥的 `DiskAccess::Slot(Arc<dyn ByteIo>)` 或 `DiskAccess::Page(Section)`，以及独立的 `Arc<dyn DiskCallbacks>`；`BackendRust` 不依赖或命名应用层 `Media`，只消费访问能力与回调。
- **单盘资源在访问期间保持有效。** Media 必须让 `size_bytes` 保持稳定，并保证 ByteIO 回调、直接指针和 Page 映射在盘存续期间有效。`Disk` 不拥有 Media 的所有权转移；建盘失败返回的介质仍由应用持有，`Disk::remove` 只返回是否完成拆除。
- **Disk 退出后的接管写回。** 系统弹出时 BackendRust 在 `StopRequest` 只做可逆准备；`StopResult` 成功前有暂存的写由 `adopt_pending` 处理。应用删除或系统冷拔后，应用仍持有 Media：
  - 内存、RAW 文件与 img 插件的 `adopt_pending` 同步写回并 `flush`；Page 盘由 `flush_page` 确认映射刷写与文件同步，失败保留记录并可重试。
  - `NetworkMedia` 把接管记录放进独立队列，由每盘 worker 先确认 Cache 排空、再按队列顺序直写远端；Cache 失败时不写接管记录，写失败放回队首重试。`adopted_count()` 与 `cache_busy()` 分开统计。
  - 宿主在 `adopted_count() == 0` 且 `cache_busy()` 为假后释放 Media（例如桌面端从 `Syncing` 回到 `Unmounted`）；用户点击停止或按 `RemovePolicy::Discard` 拆除时丢弃剩余数据并释放。仍存在未排空数据时不得释放 Media，也不得再调用其 ByteIO 或回调。
  - `BackendRust::Disk::remove` 会先停止新访问、等待在途拷贝/租约/直写归零，再按 `Adopt` 或 `Discard` 收尾；会话 `close()` 和进程退出路径按 `Discard` 处理，需要保留暂存数据时先逐盘 `remove(Adopt)`。
- **工具直接消费 ByteIO。** `yumedisk-mkfs` 的格式化核心不打开文件或动态库：插件提供整盘 `img_instance.io`（标准 ByteIO），分区组件借用整盘 ByteIO 并提供从 0 映射的有界分区 ByteIO，文件系统组件消费分区 ByteIO。`mkfs_format_disk` 不关闭、不调整容量，调用方保持整盘 ByteIO 有效到入口返回之后；`mkfs_partition_close` 只释放分区映射上下文并使视图失效。工具路径不需要 Media、`AppKernel` 或 Windows。

### 两个最小调用例

**例 1：应用管理一块盘（App-owned）。** 应用创建并持有 `Media`，在挂载和接管期间保持资源有效，`BackendRust` 只拿访问能力和独立回调：

```rust
let media: Arc<dyn host_media::Media> = Arc::new(host_media::RawFileMedia::open(
    std::path::Path::new(path),
    false,
    512,
)?);
let attached = host_media::attach_media(Arc::clone(&media));
let disk = session.create_disk(DiskParams::default(), attached.access, attached.callbacks)?;
// 建盘失败：media 仍在应用手里，可直接重试或释放。
// 系统弹出、删除或冷拔后：先停止新访问并完成 Adopt/Discard，再释放 Media。
let removed = disk.remove(backend_rust::RemovePolicy::Adopt)?;
// removed == true 后 BackendRust 不再访问该 ByteIO/回调；网络盘若 adopted_count()!=0
// 或 cache_busy() 仍为真，应用继续持有 Media 直到排空，或调用 discard_pending() 丢弃。
```

**例 2：工具直接消费 ByteIO。** 下面不创建 `Media`、不打开驱动：自定义字节源只按 ABI 1 提供四个操作，`mkfs_format_disk` 借用整盘 ByteIO，调用方在入口返回后继续拥有并释放它（完整可运行源见 [`mkfs/examples/minimal-format/main.c`](../../mkfs/examples/minimal-format/main.c)）：

```c
byteio io = {
    .abi_version = BYTEIO_ABI_VERSION,
    .struct_size = (uint32_t)sizeof(io),
    .context = my_disk,
    .size_bytes = 16ULL * 1024ULL * 1024ULL,
    .read_at = my_read,
    .write_at = my_write,
    .fill_range = my_fill,
    .flush = my_flush,
};
mkfs_format_request req = {
    .filesystem = MKFS_FILESYSTEM_FAT16,
    .partition_kind = MKFS_PARTITION_GPT,
    .sector_size = 512,
    .align_sectors = 8,
};
mkfs_format_outcome outcome;
mkfs_status status = mkfs_format_disk(&io, &req, &outcome);
/* 成功只在格式化分区、写表与整盘 byteio_flush 都完成后返回；io 仍由调用方持有。 */
```

## 2. ByteIO 的契约与实装

ByteIO 对象只有容量属性 `size_bytes` 和四个操作：`read_at`、`write_at`、`fill_range`、`flush`。不含游标、扇区、切片、`resize`、`close` 或释放入口；这些属于组件管理操作。ABI 1 的 64 位描述符为 56 字节，跨语言只传递函数表、上下文和容量。契约要求同一对象可被多线程并发调用，由提供者串行化或给出等价的线性化保证；`flush` 只承诺提供者能确认的边界，网络会话没有远端持久化屏障时返回 `UNSUPPORTED`。

| 提供者 | 实际提供的访问 | 边界与限制 |
| --- | --- | --- |
| `host_media` 内存盘（稠密/稀疏）、RAW 文件、`OtherFmtFileMedia`、`NetworkMedia` | 四操作；Windows 盘按 Media 选择 Page 或 Slot | 内存/稀疏易失；RAW 只读、未对齐、稀疏、插件和网络盘不提供 Windows Section；网络 `flush` 受下层和 Cache 规则约束，不宣称远端落盘 |
| 客户端 `Cache`（Rust crate 与 C 入口） | 缓存读写填；`flush` 先排空本层脏块再调用下层 `flush` | 下层 `UNSUPPORTED`/失败不会被本地排空掩盖；写成功只表示本地已接受 |
| `network-core` `DiskSession` | 读写填；容量取会话 metadata | 协议无持久化屏障，`flush` 返回 `UNSUPPORTED`；关闭/终态后映射 `INVALID_STATE`，只读会话拒写 |
| Storer 后端（Go） | RAM 与成功 mmap 的 RAW 交付有界内存区域；普通文件 RAW 与 img 插件交付标准 Go ByteIO | 普通文件/插件走 ByteIO；插件加载仅 `linux/amd64`、`linux/arm64`、`windows/amd64`；32 位 ARM 仅内置 raw 与内存盘 |
| `yumedisk-mkfs` 分区视图 | 把整盘 ByteIO 的有界范围映射为从 0 开始的 ByteIO | 借用整盘描述符；只读与 `flush` 错误原样传播；`mkfs_partition_close` 后失效 |
| `byteio/tests` C / Rust / Go 提供者 | 四操作、只读、范围/溢出、零长度、并发、故障注入 | 仅用于验证，易失内存 |

**Page 是另一类访问契约，不进入 ByteIO 描述符。** 客户端 Page 使用 Windows Section 句柄，由 `YumeDiskSCSI` 映射同一批页并直接服务 SRB；当前由可写 RAW 文件映射和页交付稠密内存盘提供，`flush_page` 负责确认映射刷写与文件同步（内存盘无持久化操作）。只读 RAW、未按扇区对齐的 RAW、稀疏内存盘、网络盘与插件镜像走 Slot。Storer 的“页”是有界内存区域（RAM 或成功映射的 RAW mmap），是 `storage.Access.Region`，由 `Prepared` 持有并在关闭时同步；它不提供 Section 句柄，也不与客户端共享句柄 ABI。`storage.Access` 始终只交付 Region 或不到达网络侧的 ByteIO 之一。

契约允许一个提供者实现任意合法字节源；上表只列仓库当前实际实现的组合，不把架构上可组合的方式写成现成功能。

## 3. 组件入口、有效期与终止

ByteIO 描述符本身没有关闭和引用计数，复制描述符不延长提供者寿命。各组件入口负责创建、停止和销毁：

| 组件 | 创建 / 取得 | 有效期与停止顺序 | 错误与 `flush` 确认 |
| --- | --- | --- | --- |
| C / Rust / Go 绑定 | C 内联函数；Rust `ImportedByteIo`/`export_byteio`；Go `FromC`/`Export` | 调用方先停止新调用并等待在途调用，再由提供者销毁；Go `Free` 等待在途回调后释放句柄和原生内存 | 绑定与提供者按规范顺序检查头部、范围、零长度、空指针、只读；只返回提供者确认的 `flush` 结果 |
| img 插件 | `yumedisk_img_plugin_entry()->open()` 填 `img_instance`；`img_instance_close` | 实例与模块由插件/加载器保活；`resize`、`close` 前停止所有字节访问，旧 ByteIO 副本不得跨 `resize`/`close` 使用 | 字节路径保留 ByteIO 精确状态；`flush` 要求插件把已写可写底层文件提交到持久介质；修复成功也先 `flush` |
| `OtherFmtFileMedia`（客户端） | `ImgHost` 打开后包装；`OtherFmtFileMedia::new` | 持有单个 `img_instance` 与模块保活守卫；先调用插件 `close`，再释放守卫；不在宿主逐笔加锁 | 透传插件 ByteIO；`adopt_pending` 写后 `flush`，`flush_page` 透传 |
| BackendRust | `Session::open` / `create_disk`；`Disk::remove(RemovePolicy)`；`Session::close` | `remove` 停新访问、等介质空闲、按 `Adopt`/`Discard` 收尾；`close` 逐盘按 `Discard` 收尾并 join 提交线程；`Drop` 是进程退出路径，不调用 `AkClose` | 介质失败映射到 AK 状态；`adopted_count`/`pending_write_fragments` 可观察；Page `flush_page` 失败保留盘与记录 |
| 客户端 Cache | `Cache::new`、`Cache::byteio()`；C 入口 `yumedisk_cache_create/byteio` | 宿主先停止新写、排空并等待在途访问，再 `stop()`，最后销毁；C 句柄失效后返回 `INVALID_STATE` | `flush` 先排空自身脏块再调用下层 `flush`；下层 `UNSUPPORTED`/失败原样传播；写成功仅表示本地接受 |
| 网络逻辑会话 | `NetworkRuntime::open_session` 返回 `DiskSession`；`DiskSession::byteio()` | 会话关闭/终态前有效；`close()` 停止数据面、唤醒等待、解除绑定并清理 wire 会话；重连期间操作失败或按组件规则等待 | 只读会话拒写；无持久化屏障时 `flush` 返回 `UNSUPPORTED`，关闭/终态后 `INVALID_STATE` |
| Storer `Prepared` / `Store` | `backend.Prepare`/`PrepareWithOptions` → `NewRoleRuntime` | 先准备后端再联网；退出先停接收、结束会话与在途访问、停止后台任务，再同步并关闭；等待在途回调退出后才释放 | 同步/关闭错误合并返回；RAM/mmap 通过 Region 访问，文件/插件通过 ByteIO 状态映射到 storage 错误 |
| `yumedisk-mkfs` | `mkfs_format_disk(_with_plan)`、`mkfs_partition_open(_planned)`、`mkfs_filesystem_format` | 调用方持有整盘 ByteIO 与计划句柄；分区视图用完必须 `mkfs_partition_close`；格式化器只借用分区 ByteIO | 固定顺序为规划→校验→打开分区→格式化分区→关闭分区→写表→整盘 `flush`；失败步骤在 `mkfs_format_outcome.failed_step`；`flush` 失败不报成功 |

## 4. 三种调用方式不要混为一谈

- **跨语言函数表互调**：C、Rust、Go 通过 `struct byteio` 的 56 字节描述符互相调用 `read_at`/`write_at`/`fill_range`/`flush`。这是唯一跨模块 ABI；Rust `ByteIo` trait 与 Go `ByteIO` interface 只在各自语言内使用。语言绑定只校验版本、结构和范围，不猜布局外字段。
- **动态加载入口**：img 插件导出 `yumedisk_img_plugin_entry`，加载器校验 `abi_version`、`struct_size` 和 `img_plugin_desc` 后调用 `open`/`close`；Cache C 库导出 `yumedisk_cache_*`；测试提供者导出 `byteio_test_provider_create/destroy`。这些入口的签名和参数属于各自组件，不属于 ByteIO。
- **插件自动发现**：`yumedisk-mkfs`、`windows/img-host` 和 `server/internal/imgplugin` 按可执行文件同目录固定命名 `yumedisk-img.<format>.dll/.so` 扫描并匹配扩展名。加载动态库会执行模块代码，只应加载可信插件。只有 `byteio` 函数表无法推断 `img_open_request` 的路径、打开标志、容量、扇区大小与修复授权，也无法推断缓存配置或网络会话认证材料；调用方必须从组件入口传入这些参数。开发包的 `demo_create()` 和仓库回归的 `byteio_test_provider_create(size_bytes, flags)` 分别由各自的组件约定。

## 5. 平台与验证范围

下表按阶段一至阶段三的记录列出现有验证范围；未执行的目标不标为已支持。

| 目标 | 架构 / 工具链 | 验证方式 | 结论 |
| --- | --- | --- | --- |
| Windows 11 x64 | MinGW GCC 13.1、MSVC 19.51、Go 1.25.1、Rust 1.100/1.101 | 原生运行：ByteIO 3×3 动态互调、Cache 多层、mkfs CTest 与跨语言格式化、img-host/server 插件、SDK 示例与宿主、Win11 客户端挂载/修复/弹出 | 原生实测通过 |
| Debian 11 x64 | GCC 10.2.1、CMake 3.18.4、Go 1.25.1、Rust/cargo 1.101.0 | 原生运行：ByteIO 3×3、Cache 多层、mkfs CTest/最小示例/跨语言，qemu-img/sfdisk/blkid/fsck 外部工具检查 | 原生实测通过 |
| Linux arm64 | `aarch64-linux-gnu-gcc` 交叉编译 img SDK 宿主与示例插件 | `qemu-aarch64-static` 运行 `--list`/`--new`/重开；server 仅交叉编译 | 模拟运行通过；非原生，`img-host`/客户端不在该平台运行 |
| Linux arm / arm_hf（32 位） | Go 交叉编译、测试包编译 | 仅交叉编译；server 只支持内置 raw 与内存盘；Go 绑定外部描述符 `Supported() == false` | 仅编译，未运行；32 位跨语言 ABI 未验证 |
| macOS | 未提供构建目标 | 未执行 | 未经验证；不在当前支持范围 |
| Windows 客户端 / AppKernel / 驱动 | Windows x64 | 原生运行；仅 x64 MSVC/MinGW 构建 | 其他架构不支持 |

修复与覆盖确认的边界：客户端打开已有插件镜像默认不带 `SAFE_REPAIR`，不修改镜像；`repairable` 时桌面端显式询问后以 `repair=true` 重开修复，`rust-cli` 需 `file ... repair=true`，`server` 不自动修复。`yumedisk-mkfs` 不带 `--repair` 时先无写入打开，干净盘进入覆盖确认，`repairable` 询问修复，拒绝或 EOF 返回 `ABORTED` 且不写盘；`--yes` 只跳过覆盖确认；`--new` 忽略两者并在创建文件前完成布局预检；格式化仅在格式化分区成功后写分区表，最后对整盘 `flush`。

## 6. SDK 入口

- [ByteIO 规范](../../byteio/SPEC.md) 与 [公共 C 头](../../byteio/include/byteio.h)
- [项目内 ByteIO 绑定与组件接入](../public/byteio-sdk.md)
- [img SDK 与插件 ABI](../public/img-sdk.md)
- [开发包清单与版本来源](../public/sdks.md)
- 可运行示例：[mkfs 最小整盘格式化](../../mkfs/examples/minimal-format/README.md)、[ByteIO 跨语言示例](../public/byteio-sdk.md#3-跨语言示例)、[AppKernel SDK](../public/sdks.md#appkernel-sdk)
