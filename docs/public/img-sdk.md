# img-sdk

本文档描述 `imgfmt` 公开 SDK 的两个方向：

- 左侧：`img_file` 对上提供的盘语义能力
- 右侧：`img_io` 要求宿主实现 I/O 契约

固定结构是：

```text
上层程序
  -> img_file
  -> img_io
  -> 宿主文件 / 平台 I/O
```

其中：

- `img_file` 是盘语义 / 镜像文件语义层
- `img_io` 是宿主 I/O 契约层

当前仓内接入方：

- `mkfs`：`mkfs/backend/io/stdio_file.c` 提供 `img_io` 实现，`mkfs/cmd/main.c` 调 `img_file_open`
- `imgfmt/tests`：交互式测试 shell 自带一套 `img_io`

`rust-cli`、`tauri-client`、`storer` 目前没有接入 `imgfmt`。它们接入时按同一份 `img_io`
契约自己实现宿主 I/O，SDK 不提供默认实现。

## 1. 头文件分层

| 目录 | 内容 |
| --- | --- |
| `include/img` | 通用、格式无关的公开 SDK |
| `include/imgfmt` | 格式专项公开扩展，当前只有 `VDI` |

普通业务层只依赖 `include/img`。需要读写 VDI 专项信息（UUID、块分配、修复、压缩）时再引入
`include/imgfmt/imgfmt_vdi.h`。

`include/img` 下的文件：

| 头文件 | 内容 |
| --- | --- |
| `img_api.h` | `IMG_API` 链接宏，由 `IMGFMT_SHARED_BUILD` / `IMGFMT_SHARED_USE` 决定导入导出 |
| `img_status.h` | `img_status` 返回码与 `img_status_string` |
| `img_format.h` | `img_format_kind` 格式枚举 |
| `img_io.h` | `img_io` 结构体与六个自由函数 |
| `img_file.h` | `img_file` 结构体与五个自由函数 |
| `img_open.h` | 打开参数、打开结果与 `img_file_open` |

格式专项文档入口：

- [imgfmt 总览](../projects/imgfmt/imgfmt.md)
- [VDI](../projects/imgfmt/vdi.md)

SDK 面（结构体、自由函数、打开参数、返回码和状态文本）统一由本文维护；`imgfmt` 项目文档只保留
VDI 专项行为、实现约束和到本文的链接。

## 2. 左侧 `img_file`

```c
struct img_file {
    void* context;
    uint64_t size_bytes;
    img_status (*read_at)(img_file* file, uint64_t offset, void* data, size_t length);
    img_status (*write_at)(img_file* file, uint64_t offset, const void* data, size_t length);
    img_status (*fill_range)(img_file* file, uint64_t offset, uint64_t length, uint8_t value);
    img_status (*flush)(img_file* file);
    void (*close)(img_file* file);
};
```

自由函数：

| 函数 | 说明 |
| --- | --- |
| `img_file_read_at(file, offset, data, length)` | 在校验范围后转发给 `file->read_at` |
| `img_file_write_at(file, offset, data, length)` | 在校验范围后转发给 `file->write_at` |
| `img_file_fill_range(file, offset, length, value)` | 在校验范围后转发给 `file->fill_range` |
| `img_file_flush(file)` | 转发给 `file->flush` |
| `img_file_close(file)` | 调用 `file->close` 释放内部上下文；`close` 为空时只把结构体清零 |

调用方只通过这五个自由函数访问，不直接调 `file->read_at` 一类成员。范围校验在自由函数里做，
两者重复校验没有意义。

`img_file` 没有 `resize`：盘容量由格式本身决定，扩缩容属于右侧 `img_io`。

对上层来说：

- 可以按任意偏移读写
- 可以按任意范围填充
- 不需要理解底下是 `RAW` 还是 `VDI`

## 3. 右侧 `img_io`

```c
struct img_io {
    void* context;
    uint64_t size_bytes;
    img_status (*read_at)(img_io* io, uint64_t offset, void* data, size_t length);
    img_status (*write_at)(img_io* io, uint64_t offset, const void* data, size_t length);
    img_status (*fill_range)(img_io* io, uint64_t offset, uint64_t length, uint8_t value);
    img_status (*resize)(img_io* io, uint64_t size_bytes);
    img_status (*flush)(img_io* io);
    void (*close)(img_io* io);
};
```

自由函数：

| 函数 | 说明 |
| --- | --- |
| `img_io_read_at(io, offset, data, length)` | 校验范围后转发 |
| `img_io_write_at(io, offset, data, length)` | 校验范围后转发 |
| `img_io_fill_range(io, offset, length, value)` | 校验范围后转发 |
| `img_io_resize(io, size_bytes)` | 直接转发，不做范围校验 |
| `img_io_flush(io)` | 直接转发给 `io->flush`；宿主实现必须把数据提交到持久介质 |
| `img_io_close(io)` | 调用 `io->close`；为空时把结构体清零 |

`size_bytes` 由宿主维护，`img_io_resize` 成功后必须立刻更新它。

`flush` 是持久化屏障，不是用户态缓冲刷新：调用成功返回后，此前通过这个 `img_io` 写入的
数据和 `resize` 产生的长度变更必须已经落到持久介质。只调用 `fflush` / `Flush` 一类用户态
或内核缓冲接口不满足契约，崩溃后可能丢失。典型实现是 Windows 上的 `FlushFileBuffers`
（或 `_commit`）与 POSIX 上的 `fsync`，并在失败时返回 `IMG_STATUS_IO_ERROR`。VDI 的压缩 /
丢弃事务依赖这一点：journal 没真正落盘时不能开始就地搬块。

journal 的 start marker 与 apply marker 是 512 字节的标记块，由 `img_io_write_at` 一次写入。
本 SDK 不要求任意长度的 `write_at` 原子，但宿主必须让恢复路径能区分半写。该次写崩溃后，
介质上允许留下的状态只有两种：完整的 512 字节标记；或从块首开始、内容等于合法 magic 的
非零前缀、其余字节为零（标记槽首次使用时必须是零，这正是前缀之后全零的来源）。
`imgfmt` 的判定与此一一对应：槽内容为合法 magic 的非零前缀且其后全部为零，或 magic 完整
但 version / size / CRC 不符，都判为未提交的半写标记。恢复时，start marker 半写按未提交
扩容处理，截回由块表算出的数据区末尾并打开成功；apply marker 半写按未应用处理，不重放，
校验后截回 `journal_start`。不属于任何合法 magic 前缀的非零垃圾不会被当作半写标记，而是
返回 `LAYOUT_ERROR`，且文件尺寸与内容保持不变。宿主如果无法保证这种前缀语义，必须改变
写入顺序，使崩溃后要么 magic 缺失、要么标记完整，不能依赖一次 512 字节写原子。

## 4. 格式枚举

```c
typedef enum img_format_kind {
    IMG_FORMAT_AUTO = 0,
    IMG_FORMAT_RAW = 1,
    IMG_FORMAT_VDI = 2,
    IMG_FORMAT_VMDK = 3,
    IMG_FORMAT_VHD = 4,
    IMG_FORMAT_VHDX = 5,
    IMG_FORMAT_QCOW2 = 6
} img_format_kind;
```

`img_file_open` 当前只支持 `IMG_FORMAT_AUTO`、`IMG_FORMAT_RAW`、`IMG_FORMAT_VDI`。
`VMDK` / `VHD` / `VHDX` / `QCOW2` 四个值出现在枚举里，打开时返回 `IMG_STATUS_UNSUPPORTED`。

`AUTO` 的判定方式固定为看 `img_io` 开头 72 字节（`size_bytes < 72` 时直接判 `RAW`）：

- 前 64 字节等于 `<<< Oracle VirtualBox Disk Image >>>\n`，且偏移 64 处的 `uint32` 等于
  `0xBEDA107F`，判为 `VDI`
- 其他情况一律判为 `RAW`

## 5. 统一打开入口

```c
typedef enum img_open_flags {
    IMG_OPEN_FLAG_NONE = 0,
    IMG_OPEN_FLAG_CREATE_IF_EMPTY = 1u << 0,
    IMG_OPEN_FLAG_SAFE_REPAIR = 1u << 1
} img_open_flags;

struct img_file_open_options {
    img_format_kind format;
    uint32_t open_flags;
    uint64_t create_disk_size_bytes;
    const void* format_options;
    size_t format_options_size;
};

IMG_API img_status img_file_open(
    img_io* host_io,
    const img_file_open_options* options,
    img_file* out_file);
```

参数：

| 参数 | 说明 |
| --- | --- |
| `host_io` | 宿主 `img_io`。`read_at` / `write_at` / `fill_range` / `flush` 必须非空；`flush` 必须满足第 3 节的持久化契约 |
| `options` | 打开参数。传 `NULL` 等价于 `format = IMG_FORMAT_AUTO`、其余字段为 `0` |
| `out_file` | 打开成功后写入的 `img_file`。由调用方提供存储，`img_file_close` 负责释放内部上下文 |

打开规则：

- `format == IMG_FORMAT_AUTO` 且 `format_options != NULL` 时返回 `IMG_STATUS_INVALID_ARGUMENT`。
- `format == IMG_FORMAT_AUTO`、`host_io->size_bytes == 0` 且带了 `CREATE_IF_EMPTY` 时返回
  `IMG_STATUS_INVALID_ARGUMENT`：空文件判不出格式，必须显式给 `RAW` 或 `VDI`。
- `RAW` 不接受 `format_options`，两者任一非空就返回 `IMG_STATUS_INVALID_ARGUMENT`。
- `RAW` 在空文件、带 `CREATE_IF_EMPTY`、`create_disk_size_bytes != 0` 时调用一次
  `img_io_resize` 建盘；此时 `host_io->resize` 必须非空。
- `VDI` 要求 `host_io->resize` 非空。
- `VDI` 的 `format_options` 必须是 `imgfmt_vdi_file_options`，`format_options_size` 必须正好是
  `sizeof(imgfmt_vdi_file_options)`；两者不一致返回 `IMG_STATUS_INVALID_ARGUMENT`。
- `VDI` 在空文件上打开时必须有有效的 `create_disk_size_bytes`（顶层字段或
  `format_options` 里的 `has_create_disk_size`），否则返回 `IMG_STATUS_LAYOUT_ERROR`。
  两处同时给出且数值不同时返回 `IMG_STATUS_INVALID_ARGUMENT`。
- 带 `IMG_OPEN_FLAG_SAFE_REPAIR` 且解析为 `VDI` 时，打开后按
  `IMGFMT_VDI_REPAIR_ALL_SAFE` 做一次检查修复；修复失败会关闭已经打开的文件并返回错误。
  具体修复了哪些项由独立的 `imgfmt_vdi_file_check_and_repair` 返回。

返回值：

- 失败时 `out_file` 被清零，调用方不需要 `img_file_close`。
- 成功时 `out_file` 已填好五个函数指针，可以直接使用。

`RAW` 没有单独的公开打开函数，也没有格式专项公开头；`RAW` 和 `VDI` 都走 `img_file_open`。
宿主文件路径、是否允许“存在即报错”这类策略属于各程序自己的 `img_io` 打开层，不在这个 SDK 里。

## 6. `VDI` 专项接口

```c
IMG_API img_status imgfmt_vdi_file_get_info(img_file* file, imgfmt_vdi_file_info* info);
IMG_API img_status imgfmt_vdi_file_get_uuids(img_file* file, imgfmt_vdi_uuid_set* uuids);
IMG_API img_status imgfmt_vdi_file_set_uuids(img_file* file, const imgfmt_vdi_uuid_set* uuids);
IMG_API img_status imgfmt_vdi_file_regenerate_uuids(img_file* file, uint32_t regenerate_flags);
IMG_API img_status imgfmt_vdi_file_check_and_repair(
    img_file* file,
    uint32_t repair_flags,
    imgfmt_vdi_repair_result* result);
IMG_API img_status imgfmt_vdi_file_discard_range(img_file* file, uint64_t offset, uint64_t length);
IMG_API img_status imgfmt_vdi_file_compact(img_file* file);
```

| 函数 | 说明 |
| --- | --- |
| `imgfmt_vdi_file_get_info` | 取镜像类型、盘容量、块大小、块数、已分配块数、宿主文件大小 |
| `imgfmt_vdi_file_get_uuids` | 取 image / modify / link / parent 四个 UUID |
| `imgfmt_vdi_file_set_uuids` | 写入四个 UUID |
| `imgfmt_vdi_file_regenerate_uuids` | 按 `imgfmt_vdi_uuid_regenerate_flags` 重新生成选定 UUID |
| `imgfmt_vdi_file_check_and_repair` | 按 `imgfmt_vdi_repair_flags` 检查并修复，返回实际修复项 |
| `imgfmt_vdi_file_discard_range` | 释放区间覆盖的动态块，只支持 `IMGFMT_VDI_IMAGE_TYPE_DYNAMIC` |
| `imgfmt_vdi_file_compact` | 重排块分配、收缩宿主文件，只支持 `IMGFMT_VDI_IMAGE_TYPE_DYNAMIC` |

结构：

| 结构 | 字段 |
| --- | --- |
| `imgfmt_vdi_file_options` | `has_create_disk_size` / `create_disk_size_bytes` / `has_create_image_type` / `create_image_type` / `has_create_block_size` / `create_block_size_bytes` / `has_create_block_extra` / `create_block_extra_bytes` |
| `imgfmt_vdi_uuid_set` | `image_uuid[16]` / `modify_uuid[16]` / `link_uuid[16]` / `parent_uuid[16]` |
| `imgfmt_vdi_file_info` | `image_type` / `disk_size_bytes` / `block_size_bytes` / `block_extra_bytes` / `blocks_in_image` / `blocks_allocated` / `host_size_bytes` |
| `imgfmt_vdi_repair_result` | `applied_flags` / `blocks_allocated` / `host_size_bytes` |

`imgfmt_vdi_file_options` 里 `has_*` 为 `0` 的项表示“用默认值”，不是“用 0”。创建默认值、
修复项含义和已确认的检查缺口见 [VDI](../projects/imgfmt/vdi.md)。

## 7. 返回码

```c
typedef enum img_status {
    IMG_STATUS_OK = 0,
    IMG_STATUS_USAGE = 1,
    IMG_STATUS_INVALID_ARGUMENT = 2,
    IMG_STATUS_NOT_FOUND = 3,
    IMG_STATUS_ALREADY_EXISTS = 4,
    IMG_STATUS_IO_ERROR = 5,
    IMG_STATUS_UNSUPPORTED = 6,
    IMG_STATUS_LAYOUT_ERROR = 7,
    IMG_STATUS_NO_MEMORY = 8,
    IMG_STATUS_NOT_IMPLEMENTED = 9,
    IMG_STATUS_ABORTED = 10
} img_status;
```

| 返回码 | 典型含义 |
| --- | --- |
| `IMG_STATUS_OK` | 操作完成 |
| `IMG_STATUS_USAGE` | 命令行或调用方式错误，工具层使用 |
| `IMG_STATUS_INVALID_ARGUMENT` | 空指针、非法长度、非法参数组合 |
| `IMG_STATUS_NOT_FOUND` | 目标不存在，工具层使用 |
| `IMG_STATUS_ALREADY_EXISTS` | 目标已存在且不允许覆盖，工具层使用 |
| `IMG_STATUS_IO_ERROR` | 宿主 `img_io` 读写失败 |
| `IMG_STATUS_UNSUPPORTED` | 格式或能力当前未实现 |
| `IMG_STATUS_LAYOUT_ERROR` | 越界访问、范围非法、镜像布局不成立 |
| `IMG_STATUS_NO_MEMORY` | 分配失败 |
| `IMG_STATUS_NOT_IMPLEMENTED` | 预留返回码，当前没有路径返回它 |
| `IMG_STATUS_ABORTED` | 操作被上层中止，`mkfs` 在交互取消时使用 |

SDK 同时提供状态文本查询：

```c
IMG_API const char* img_status_string(img_status status);
```

返回稳定的小写 ASCII 文本：`ok`、`usage`、`invalid-argument`、`not-found`、`already-exists`、
`io-error`、`unsupported`、`layout-error`、`no-memory`、`not-implemented`、`aborted`；未知值返回
`unknown`。该文本用于日志和命令行提示，不替代返回码做分支判断。

SDK 层只使用这些枚举值，不额外定义错误文本。`mkfs` 用 `mkfs_status` 做同值别名，
不引入第二套错误码。

## 8. 范围逻辑

`img_io` 的合法访问区间始终是 `[0, size_bytes)`。`img_io_read_at` / `img_io_write_at` /
`img_io_fill_range` 共用同一段校验：

- `size_bytes == 0` 返回 `IMG_STATUS_LAYOUT_ERROR`
- `offset > size_bytes` 返回 `IMG_STATUS_LAYOUT_ERROR`
- `length > size_bytes - offset` 返回 `IMG_STATUS_LAYOUT_ERROR`

因此越界访问直接失败，不会偷偷扩容。`img_file` 的自由函数用的是同一套校验，比较对象是
`file->size_bytes`。

## 9. `resize` 语义

`img_io_resize(target_size)` 只做尾部变更，目标值就是最终绝对大小。

固定语义：

- 不能做中间插入
- 不能做中间删除
- 不能替上层搬数据
- 变大还是变小由 `img_io` 自己根据旧 `size_bytes` 判断
- 成功后 `size_bytes` 立即更新
- `target_size == 0` 合法，表示进入空文件状态

`img_io_resize` 本身不做范围校验，也不检查 `size_bytes` 是否刷新；这两件事由实现负责。

## 10. 填充语义

`fill_range` 是按字节值填充，不限定为清零。

因此：

- 清零只是 `value = 0`
- 需要 `0xFF` 或其他固定值时也走同一接口

## 11. 常见坑

- 不要把左侧 `img_file` 和右侧 `img_io` 混成一个层。
- 不要把 `img_io` 当成镜像格式层。
- 不要让上层直接依赖右侧宿主文件细节。
- 不要把宿主文件路径、创建策略、平台文件行为塞进核心 `img_io` SDK 头里。
- 不要让每个上层程序都自己再分发一次 `raw/vdi/...`。
- 不要在 `write_at` 越界时自动扩容。
- 不要把 `img_io_resize` 做成“帮上层保数据”的智能层。
- 不要假设 `resize` 后新增区间一定已经被慢速填充。
- 不要让 `size_bytes` 在 `resize` 成功后保持旧值。
- 不要把 `fill_range` 收成“只能清零”。
- 不要把 `size_bytes == 0` 当成可直接读写的正常文件。
- 不要给 `RAW` 传 `format_options`。
- 不要用 `IMG_FORMAT_AUTO` 去打开一个空文件再指望它猜出格式。
- 不要在 `img_file_close` 之后继续使用 `img_file` 里的函数指针，内部上下文已经被释放。

## 12. 用法示意

```text
上层程序
  -> 调用 img_file 的盘语义接口
  -> img_file 再调用右侧 img_io
  -> 程序自己的 img_io 实现
  -> 程序自己的宿主文件 API
```

只看右侧：

```text
程序自己的 file / imgfmt
  -> 调用 img_io_read_at / write_at / resize / flush
  -> 程序自己的 img_io 实现
  -> 程序自己的宿主文件 API
```

最小调用顺序：

1. 程序创建自己的 `img_io` 实现对象并填好六个函数指针与 `size_bytes`
2. 组装 `img_file_open_options`，给出 `format`、`open_flags`、`create_disk_size_bytes`
3. 调用 `img_file_open(host_io, &options, &file)`
4. 按范围语义发起读写 / 填充
5. 完成后调用 `img_file_flush`
6. 最后调用 `img_file_close`，再释放 `img_io`
