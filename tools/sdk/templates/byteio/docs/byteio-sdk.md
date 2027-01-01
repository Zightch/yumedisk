# ByteIO SDK API 与边界

本说明是包内参考。行为规范的唯一来源是 [`SPEC.md`](../SPEC.md)，公共 ABI 头是 [`include/byteio.h`](../include/byteio.h)。快速开始与构建命令见 [`README.md`](../README.md)。

## 对象与 ABI {{BYTEIO_ABI_VERSION}}

ByteIO 是有限、逻辑连续、按字节随机寻址的访问能力。对象只有容量属性 `size_bytes` 与四个操作：

- `read_at(offset, data, length)`：读 `[offset, offset + length)`。
- `write_at(offset, data, length)`：写同一范围，不改变容量。
- `fill_range(offset, length, value)`：把范围内每个字节设为 `value`，不改变容量。
- `flush()`：对调用前已成功返回的修改提供提供者可确认的完成边界。

ByteIO 不含游标、扇区、切片、`resize`、`close`、修复或释放入口；这些属于组件管理操作。64 位 `struct byteio` 固定为 56 字节：

| 偏移 | 字段 | 说明 |
| --- | --- | --- |
| 0 | `abi_version` | 必须等于 `BYTEIO_ABI_VERSION`（本包为 {{BYTEIO_ABI_VERSION}}） |
| 4 | `struct_size` | 必须等于 `sizeof(byteio)` |
| 8 | `context` | 提供者私有状态，不跨语言解释 |
| 16 | `size_bytes` | 当前容量 |
| 24 | `read_at` | 读回调 |
| 32 | `write_at` | 写回调 |
| 40 | `fill_range` | 填充回调 |
| 48 | `flush` | 同步回调 |

检查顺序固定：对象/ABI/回调完整性 → 范围与溢出 → 零长度直接成功 → 非零空指针 → 只读拒绝 → 执行。失败不得报告部分成功；成功写入或填充对同一对象后续无竞争读取可见。提供者必须支持同一对象的并发调用并给出线性化保证；复制描述符不增加引用计数，也不延长实例或模块寿命。

## 状态码

| 值 | 名称 | 含义 |
| --- | --- | --- |
| 0 | `BYTEIO_STATUS_OK` | 整个请求完成 |
| 1 | `BYTEIO_STATUS_INVALID_ARGUMENT` | 对象/ABI/回调/非零空缓冲无效 |
| 2 | `BYTEIO_STATUS_OUT_OF_RANGE` | 范围不在容量内或加法溢出 |
| 3 | `BYTEIO_STATUS_READ_ONLY` | 只读对象上的非零写/填充 |
| 4 | `BYTEIO_STATUS_IO_ERROR` | 底层失败、短读写或提供者错误 |
| 5 | `BYTEIO_STATUS_UNSUPPORTED` | 无法确认所需语义（例如无持久化屏障的 `flush`） |
| 6 | `BYTEIO_STATUS_INVALID_STATE` | 实例或模块已停止/释放 |

## 三种语言绑定

### C（`../include/byteio.h`）

`byteio_is_valid` 检查描述符，`byteio_check_range` 区分无效描述符与越界，`byteio_range_valid` 只返回是否有效。字节操作为 `byteio_read_at`、`byteio_write_at`、`byteio_fill_range`、`byteio_flush`。头文件不分配资源；提供者负责创建和销毁实例、保持描述符、回调和 `context` 有效，并保证并发回调安全。

### Rust（`../rust/Cargo.toml`）

- `ByteIo` trait：`size_bytes`、`read_at`、`write_at`、`fill_range`、`flush`；只在 Rust 内使用。必须显式实现填充。需要分块时先检查完整范围与权限，在整段保护下调用 `fill_chunks`，回调直接写底层。拆分请求的提供者可在同一实例的所有读写填充入口共享 `RangeLock`。默认同步返回 `Unsupported`，提供者应显式实现能确认的同步语义。
- `Status` 与 `validate_range`：映射状态和检查范围。
- `RawByteIo`：与 C ABI 对齐的 56 字节布局，编译期断言大小与偏移。
- `ImportedByteIo::from_raw` 借用经验证的外部描述符，`copy_from` 复制描述符；两者均不拥有底层实例或模块。
- `export_byteio` / `release_byteio`：导出实现为 C 描述符并释放；回调用 `catch_unwind` 阻止 panic 越过 ABI。释放前停止全部调用并等待在途调用；导出对象实现必须满足并发契约（`ByteIo: Send + Sync`）。

### Go（`../go/go.mod`，module `yumedisk/byteio`）

- `ByteIO` interface：`SizeBytes`、`ReadAt`、`WriteAt`、`FillRange`、`Flush`；只在 Go 内使用。
- `Status`、`Error`、`StatusOf`、`ABI_VERSION`、`Supported`。
- `FromC(unsafe.Pointer)`：校验头部后返回借用视图，用 `runtime.KeepAlive` 保持缓冲和描述符存活。
- `Export(ByteIO)` / `Free`：用原生内存描述符和整数句柄注册表导出。调用方先停止并排空访问；`Free` 移除句柄，等待该实例已登记的回调退出再释放描述符。不能在回调内释放自身。绑定依赖 `github.com/ebitengine/purego`，不要求 cgo；32 位目标 `Supported()` 为假，外部描述符导入/导出返回 `UNSUPPORTED`，Go 内接口仍可使用。

## `flush` 的边界

| 提供者 | 返回 `OK` 的边界 |
| --- | --- |
| 易失内存 / 示例提供者 | 此前写入对同一对象可见；不承诺进程退出或掉电后保留 |
| RAW 文件 | 映射写回与文件句柄同步完成；失败返回 `IO_ERROR` |
| 镜像插件 | 插件把此前写入的可写底层文件提交到持久介质并完成持久化屏障 |
| Cache | 先排空本层脏块到下层，再调用下层 `flush`；下层 `UNSUPPORTED`/失败原样传播 |
| 网络逻辑会话 | 协议无持久化屏障，返回 `UNSUPPORTED`；关闭/终态返回 `INVALID_STATE` |

`flush` 成功不承诺跨对象事务或回滚；失败不默认回滚已修改字节。

## 生命周期与释放顺序

1. 提供者通过自己的组件入口创建实例并填写 ABI {{BYTEIO_ABI_VERSION}} 描述符；组件入口负责参数校验和实例所有权。
2. 调用方在实例有效期内调用四操作；不得在调用期间移动或释放非零长度缓冲区。
3. 需要 `resize`、关闭或卸载时，先停止新调用并等待所有在途调用与后台访问结束。
4. 提供者销毁实例（以及模块）；`byteio` 副本和 Go 借用视图在销毁后不得再使用。Rust 导出用 `release_byteio`，Go 导出用 `Free`，C 提供者用自身释放函数。
5. 释放模块后才可卸载动态库；卸载后不得再调用其入口或回调。

## 示例与组件入口

`examples/host.c` 按参数选择两个库，调用提供者的 `demo_create`，将返回值借给消费者的 `demo_use`，最后调用提供者的 `demo_destroy`。三个库各自实现相同的入口。每个进程只跑一种组合；实例释放后模块保持加载到进程退出，避免卸载仍在运行的 Go runtime。

这三个入口是示例自行约定的同步调用。更换组件时，创建参数、停止条件和销毁入口由该组件决定。ByteIO 描述符只约定字节访问。
