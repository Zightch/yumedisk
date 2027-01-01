# img-sdk

本文档描述 `mkfs` 公开 SDK：插件对上提供的逻辑磁盘 `img_instance`（嵌入标准 ByteIO）、状态码，以及 `mkfs` 加载格式插件使用的版本化 C ABI。

固定结构是：

```text
yumedisk-mkfs
  -> loader
  -> yumedisk-img.<format>.dll/.so
  -> img_instance（管理 + 嵌入 byteio）
  -> 插件自己持有的文件对象（FILE* / OS 句柄）
```

插件自己打开和操作主文件、父盘、分段文件等底层文件，对上层只呈现一个从 `0` 开始的连续逻辑磁盘。公开面只包含 `img_instance` 管理辅助函数、嵌入的标准 ByteIO 和插件加载所需的最小 ABI，不包含格式枚举、格式专项接口或宿主回调表。

版本约定：已发布的 img 插件 ABI 1 保持冻结；下一发布版为 ABI 2（`IMG_PLUGIN_ABI_VERSION == 2`），64 位 `img_instance` 为 88 字节并嵌入 `byteio io`，`io.size_bytes` 是唯一公开容量。早期未发布的开发二进制也曾使用编号 2 或更高开发编号，版本检查无法区分同号的两种布局；全部宿主、第一方插件与第三方插件必须用当前头文件和当前源码重建，加载器拒绝 ABI 1 等旧版本并检查结构布局完整性。

## 1. 公开头文件

公开头文件位于 `mkfs/include/img/`，并配套根目录 `byteio/include/byteio.h` 标准头；SDK 包把 `byteio.h` 一并放在 `include/img/` 下。第三方插件只需要公开头和一个 C11 或 C++ 编译器。ByteIO 规范、C/Rust/Go 绑定与跨语言示例见 [`byteio-sdk.md`](./byteio-sdk.md) 和 [`byteio/SPEC.md`](../../byteio/SPEC.md)。

| 头文件 | 内容 |
| --- | --- |
| `img_status.h` | `img_status` 返回码与内联 `img_status_string` |
| `img_instance.h` | ABI 2 `img_instance` 实例管理结构（嵌入标准 `byteio`）与管理辅助函数 |
| `img_plugin.h` | 插件入口、描述结构、打开参数、打开标志、打开结果和导出宏 |
| `byteio.h` | 根目录 ByteIO 标准的公共头（SDK 中位于 `include/img/byteio.h`），`img_instance.io` 使用同一 ABI v1 |

四个头文件都带 `extern "C"` 保护，C 和 C++ 看到相同的结构体布局、函数指针类型和枚举值。公开访问函数以头文件内联方式实现，不依赖额外运行时库。

## 2. 逻辑磁盘 `img_instance`

ABI 2 把镜像实例管理与字节访问分开。`img_instance` 只保留实例管理，字节访问直接使用嵌入的根目录标准 `byteio` 描述符（`abi_version = 1`，64 位布局 56 字节）；`io.size_bytes` 是公开实例唯一容量来源：

```c
struct img_instance {
    void* context;
    byteio io;                    /* 标准 ByteIO：read_at/write_at/fill_range/flush */
    img_status (*resize)(img_instance* instance, uint64_t size_bytes);
    img_status (*image_state)(img_instance* instance, img_image_state* out_state);
    void (*close)(img_instance* instance);
};
```

`img_instance` 在 64 位平台上为 88 字节（偏移 0 管理上下文、8 嵌入 `byteio`、64 `resize`、72 `image_state`、80 `close`），非 64 位平台以编译器实际布局为准。管理与 `byteio.context` 可以指向不同提供者上下文；`byteio` 副本不延长实例与模块寿命。字节操作只使用 `byteio_read_at` / `byteio_write_at` / `byteio_fill_range` / `byteio_flush`（传入 `&instance.io` 或已持有的 `byteio*`），不另设字节包装函数。`img_status` 与 `byteio_status` 数值和语义不同：字节路径保留 ByteIO 精确状态（`INVALID_ARGUMENT` / `OUT_OF_RANGE` / `READ_ONLY` / `IO_ERROR` / `UNSUPPORTED` / `INVALID_STATE`），只在返回 `img_status`/mkfs 状态的边界显式转换一次。

管理辅助函数：

| 函数 | 行为 |
| --- | --- |
| `img_instance_is_complete(instance)` | 校验实例指针、三个管理回调非空及嵌入 `byteio` ABI 完整 |
| `img_instance_resize(instance, size_bytes)` | 管理操作：停止旧 ByteIO 访问后调用 `resize`，成功后更新 `io.size_bytes`；提供者可在回调中同步替换 `io.context` 与回调 |
| `img_instance_image_state(instance, &state)` | 管理操作：查询实例镜像状态，先置 `UNKNOWN` |
| `img_instance_close(instance)` | 管理操作：调用方先停止所有字节访问并等待在途调用，再关闭插件上下文和句柄；加载器或宿主随后释放插件模块引用，模块卸载不早于 `close` 返回 |

对象由插件在 `open` 中创建，`close` 释放插件分配的全部内存和 OS 句柄；上层不释放插件分配的内存。直接取得插件 ByteIO 的组件（如 `OtherFmtFileMedia`）直接使用 `&instance.io`，不再为每次读写加宿主导出层或包装回调；底层并发保护由插件提供者负责。BackendRust 的非直接访问路径允许读复制与写提交重叠，调用方也可能从多个线程调用同一 ByteIO，因此提供者必须对每个实例的嵌入 ByteIO 回调做并发保护；第一方 RAW / VDI / VMDK / QCOW2 在实例上串行化 `read_at` / `write_at` / `fill_range` / `flush`，`resize` 与 `close` 仍要求调用方先停止所有字节访问。管理实例保持单一所有者；描述符复制不续命；提供者模块必须保活到 `close` 返回。

### 2.1 范围语义

- 合法访问区间是 `[0, io.size_bytes)`。
- `byteio_read_at`、`byteio_write_at`、`byteio_fill_range` 在公开调用入口校验范围；越界返回 `BYTEIO_STATUS_OUT_OF_RANGE`，空缓冲区指针在非零长度返回 `BYTEIO_STATUS_INVALID_ARGUMENT`，只读写/填充由提供者返回 `BYTEIO_STATUS_READ_ONLY`。
- `byteio_write_at` 不因越界而扩容。
- `length == 0` 且 `offset <= io.size_bytes` 返回成功（包括只读对象）。
- `byteio_fill_range` 按字节值填充，不限定为清零。
- `io.size_bytes` 由插件维护；`img_instance_resize` 成功后立即更新。

### 2.2 `resize` 语义

`img_instance_resize(target_size)` 调整逻辑盘容量，不向上层表示底层文件截断或扩展：

- 成功后 `io.size_bytes` 更新为目标值，旧区间 `[0, min(old, new))` 保持不变。
- 扩容新增区间默认读零；插件可以不立即分配物理块。
- 缩容丢弃新区间之外的数据。
- 不满足格式块大小、布局偏移或分段约束时返回错误；失败时逻辑容量、旧 `byteio` 描述符和已有数据保持不变，可用范围与重新取得能力按旧容量继续有效。
- 提供者可以在 `resize` 回调成功后更换 `io.context` 或 `byteio` 回调；调用方必须重新从实例取得当前嵌入描述符，不能只改容量或继续使用旧 ByteIO 副本。`mkfs` loader 的包装在成功时刷新整个 `byteio` 描述符，不用只改 `size_bytes` 的简化路径。
- 底层文件的截断、扩展、块表更新和分段增删由插件完成，`mkfs` 不接触这些细节。

### 2.3 `flush` 与 `close`

`byteio_flush` 是持久化屏障：返回成功前，插件必须把该逻辑盘此前写入的全部可写底层文件提交到持久介质。只刷新用户态缓冲不满足契约。`img_instance_close` 不代替 `flush`；改变容量前必须停止旧 ByteIO 访问，成功后用新容量重新取得 ByteIO，旧 ByteIO 副本不得跨 `resize`/`close` 使用。

`img_instance_close` 释放插件分配的内存和文件句柄，之后上层不再使用该 `img_instance`。模块由加载器和宿主共同保活：`mkfs` 在 `img_instance_close` 返回后卸载本次模块，`OtherFmtFileMedia` 在调用插件 `close` 后释放保活守卫，`server/internal/imgplugin` 在 `Instance.Close` 调用插件 `close` 后释放模块引用；最后一次引用释放时才卸载模块。

## 3. 状态码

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
    IMG_STATUS_ABORTED = 10,
    IMG_STATUS_PLUGIN_NOT_FOUND = 11,
    IMG_STATUS_PLUGIN_LOAD_FAILED = 12,
    IMG_STATUS_PLUGIN_ENTRY_MISSING = 13,
    IMG_STATUS_PLUGIN_ABI_VERSION_MISMATCH = 14,
    IMG_STATUS_PLUGIN_STRUCT_SIZE_MISMATCH = 15,
    IMG_STATUS_PLUGIN_EXTENSION_INVALID = 16,
    IMG_STATUS_PLUGIN_EXTENSION_CONFLICT = 17,
    IMG_STATUS_PLUGIN_NO_MATCH = 18
} img_status;
```

| 返回码 | 含义 |
| --- | --- |
| `IMG_STATUS_OK` | 操作完成 |
| `IMG_STATUS_USAGE` | 命令行用法错误，工具层使用 |
| `IMG_STATUS_INVALID_ARGUMENT` | 参数、指针、范围或格式名非法 |
| `IMG_STATUS_NOT_FOUND` | 目标文件或父盘、分段文件不存在 |
| `IMG_STATUS_ALREADY_EXISTS` | `must-create` 与已有文件冲突 |
| `IMG_STATUS_IO_ERROR` | 文件读写、截断、刷盘或打开失败 |
| `IMG_STATUS_UNSUPPORTED` | 格式或操作当前不支持 |
| `IMG_STATUS_LAYOUT_ERROR` | 镜像布局、块表或 journal 不成立 |
| `IMG_STATUS_NO_MEMORY` | 分配失败 |
| `IMG_STATUS_NOT_IMPLEMENTED` | 预留返回码 |
| `IMG_STATUS_ABORTED` | 操作被中止 |
| `IMG_STATUS_PLUGIN_NOT_FOUND` | 插件文件不存在 |
| `IMG_STATUS_PLUGIN_LOAD_FAILED` | 动态库加载失败 |
| `IMG_STATUS_PLUGIN_ENTRY_MISSING` | 插件缺少入口符号 |
| `IMG_STATUS_PLUGIN_ABI_VERSION_MISMATCH` | 插件 ABI 版本不匹配 |
| `IMG_STATUS_PLUGIN_STRUCT_SIZE_MISMATCH` | 插件描述结构大小不匹配 |
| `IMG_STATUS_PLUGIN_EXTENSION_INVALID` | 插件扩展名声明非法 |
| `IMG_STATUS_PLUGIN_EXTENSION_CONFLICT` | 多个插件声明同一扩展名 |
| `IMG_STATUS_PLUGIN_NO_MATCH` | `AUTO` 找不到匹配扩展名的插件 |

`img_status_string(status)` 返回稳定的小写 ASCII 文本，用于日志和命令行提示；分支判断使用返回码。

## 4. 插件 ABI

### 4.1 入口符号

每个插件导出固定 C 符号：

```c
const img_plugin_desc* yumedisk_img_plugin_entry(void);
```

插件实现使用公开头提供的宏：

```c
IMG_PLUGIN_ENTRY const img_plugin_desc* yumedisk_img_plugin_entry(void)
{
    return &MY_DESC;
}
```

`IMG_PLUGIN_ENTRY` 在 Windows 展开为 `extern "C" __declspec(dllexport)`（C++）或 `__declspec(dllexport)`（C），在 GCC/Clang 上展开为默认可见性属性。入口返回的描述结构在模块生命周期内保持有效。

### 4.2 描述结构

```c
typedef struct img_plugin_desc {
    uint32_t abi_version;
    uint32_t struct_size;
    const char* const* extensions;
    uint32_t extension_count;
    uint32_t reserved;
    img_plugin_open_fn open;
} img_plugin_desc;
```

字段：

| 字段 | 说明 |
| --- | --- |
| `abi_version` | 等于 `IMG_PLUGIN_ABI_VERSION`（当前 `2`） |
| `struct_size` | 等于 `sizeof(img_plugin_desc)` |
| `extensions` | 扩展名数组，每项是以小写 `.` 开头、不含路径分隔符的 UTF-8 字符串 |
| `extension_count` | 扩展名数量；`0` 表示只供显式 `--format <name>` 使用，不参与 `AUTO` |
| `reserved` | ABI 2 中为 `0` |
| `open` | 打开逻辑盘的函数指针，不能为空 |

加载器先检查入口、`abi_version`、`struct_size` 和 `open`，再校验扩展名声明。C 加载器、`windows/img-host` 和 `server/internal/imgplugin` 只接受 ABI 2，在调用 `open` 前拒绝 ABI 1 等版本不匹配的插件；`img_instance` 完整性还要求管理回调与嵌入 `byteio` 头部（ABI 1、56 字节、四回调）齐全。C 加载器返回 `IMG_STATUS_PLUGIN_ABI_VERSION_MISMATCH`。扩展名只允许 `[a-z0-9_-]` 且以 `.` 开头，长度不超过 `IMG_PLUGIN_EXTENSION_MAX`，同一插件内不能重复。

### 4.3 打开参数

```c
typedef enum img_open_flags {
    IMG_OPEN_FLAG_NONE = 0,
    IMG_OPEN_FLAG_OPEN_EXISTING = 1u << 0,
    IMG_OPEN_FLAG_ALLOW_CREATE = 1u << 1,
    IMG_OPEN_FLAG_MUST_CREATE = 1u << 2,
    IMG_OPEN_FLAG_READ_ONLY = 1u << 3,
    IMG_OPEN_FLAG_SAFE_REPAIR = 1u << 4
} img_open_flags;

typedef struct img_open_request {
    const char* path;
    uint32_t open_flags;
    uint32_t sector_size;
    uint64_t create_size_bytes;
    const void* reserved;
    uint64_t reserved_size;
} img_open_request;

typedef enum img_image_state {
    IMG_IMAGE_STATE_UNKNOWN = 0,
    IMG_IMAGE_STATE_CLEAN = 1,
    IMG_IMAGE_STATE_REPAIRABLE = 2,
    IMG_IMAGE_STATE_UNREPAIRABLE = 3
} img_image_state;

typedef struct img_open_result {
    uint32_t struct_size;
    img_image_state image_state;
} img_open_result;

typedef img_status (*img_plugin_open_fn)(
    const img_open_request* request,
    img_instance* out_instance,
    img_open_result* out_result);
```

| 字段 | 说明 |
| --- | --- |
| `path` | UTF-8 主路径；Windows 插件通过自己的路径处理或私有封装转为宽字符 |
| `open_flags` | 打开策略组合 |
| `sector_size` | 请求的分区/文件系统扇区大小；`0` 表示使用插件默认值，插件不支持该扇区大小时在 `open` 返回 `UNSUPPORTED` |
| `create_size_bytes` | 新建逻辑盘的容量；已有文件忽略 |
| `reserved` / `reserved_size` | 保留扩展字段，ABI 2 中为 `NULL` / `0` |

`img_open_result` 字段：

| 字段 | 说明 |
| --- | --- |
| `struct_size` | 调用方初始化为 `sizeof(img_open_result)`；插件入口检查 `out_result != NULL` 且 `struct_size == sizeof(img_open_result)`，不满足返回 `INVALID_ARGUMENT` |
| `image_state` | 本次 `open` 的镜像状态：`UNKNOWN` / `CLEAN` / `REPAIRABLE` / `UNREPAIRABLE` |

`out_result` 是必填参数。插件入口先把 `image_state` 置为 `IMG_IMAGE_STATE_UNKNOWN`，再按本次打开结果填写；打开结果通过 `out_result` 返回，实例管理可通过 `img_instance_image_state` 查询当前状态。应用打开成功时直接使用返回的 `img_instance` 与 `&instance.io`，打开失败时不保留句柄。

打开策略：

- `OPEN_EXISTING`：只打开已有文件；文件不存在返回 `NOT_FOUND`。
- `ALLOW_CREATE`：文件存在则打开，不存在则按 `create_size_bytes` 创建。
- `MUST_CREATE`：要求新建；文件已存在返回 `ALREADY_EXISTS`。
- `READ_ONLY`：只读打开；ByteIO 写入/填充返回 `BYTEIO_STATUS_READ_ONLY`，`img_instance_resize` 返回 `UNSUPPORTED`；成功打开本身返回 `OK` 和有效 `img_instance`。
- `SAFE_REPAIR`：允许插件在可写打开已有镜像时执行其格式定义的安全修复。不带 `SAFE_REPAIR` 的打开不写文件，包括 VDI journal 重放/回滚、未提交尾部截断等所有打开期恢复和规范化动作；检测到可修复项时只返回 `LAYOUT_ERROR` 和 `REPAIRABLE`，不返回有效 `img_instance`。可写 `SAFE_REPAIR` 完成修复并 `flush` 后返回 `OK` 和 `CLEAN`；对干净镜像是 no-op。`SAFE_REPAIR` 不改变既有 `img_status` 枚举值。

组合约束：

- `MUST_CREATE` 不能与 `OPEN_EXISTING`、`ALLOW_CREATE` 或 `READ_ONLY` 同时出现。
- `ALLOW_CREATE` 不能与 `OPEN_EXISTING` 同时出现。
- 未带任何创建标志时按 `OPEN_EXISTING` 处理。
- `MUST_CREATE | SAFE_REPAIR` 对所有插件统一返回 `UNSUPPORTED` 和 `UNKNOWN`，不创建文件；第一方插件由 `mkfs/formats/common/file_ops.c` 的 `validate_open_flags` 统一检查，插件自身不重复判断。

`MUST_CREATE` 必须排他创建，不能在检查存在性后以截断方式打开。宿主不能根据一次路径检查判断文件归属，插件报错时不得自行按该路径删除文件。

打开成功时插件填充 `out_instance`、填写 `out_result` 并返回 `IMG_STATUS_OK`。失败时返回错误状态；若插件已创建实例并填入 `close`，加载器在卸载模块前关闭该实例一次，调用方不保留半开句柄。父盘或任一分段缺失、格式版本不支持、已有文件与 `MUST_CREATE` 冲突都在 `open` 返回错误。

### 4.4 状态与返回码矩阵

下表适用于所有插件，包括 `raw`：

| 打开条件与镜像情况 | `open` 返回 | `image_state` | 写入与句柄 |
| --- | --- | --- | --- |
| 镜像干净，打开或创建成功（含带 `SAFE_REPAIR`、`READ_ONLY` 的合法 flags） | `OK` | `CLEAN` | 返回有效 `img_instance`；`SAFE_REPAIR` 不执行修复；`READ_ONLY` 打开后的写、`fill_range`、`resize` 由插件按既有规则拒绝 |
| 存在可安全修复项，不带 `SAFE_REPAIR`（可写或只读打开） | `LAYOUT_ERROR` | `REPAIRABLE` | 不写盘，不返回有效 `img_instance` |
| 存在可安全修复项，可写且带 `SAFE_REPAIR` | `OK` | `CLEAN` | 完成该插件定义的安全修复并 `flush`，返回有效 `img_instance` |
| 存在可安全修复项，`READ_ONLY \| SAFE_REPAIR` | `UNSUPPORTED` | `REPAIRABLE` | 不写盘，需要写权限 |
| 不可修复或不合法镜像（含带 `SAFE_REPAIR`） | `LAYOUT_ERROR` | `UNREPAIRABLE` | 不写盘 |
| 不支持的特性或格式版本 | 既有 `UNSUPPORTED` | `UNKNOWN` | 不写盘 |
| 文件不存在、I/O 或参数错误 | 既有错误状态 | `UNKNOWN` | 按对应错误处理 |
| `MUST_CREATE \| SAFE_REPAIR` | `UNSUPPORTED` | `UNKNOWN` | 不创建文件 |

第一方插件按格式划分的修复项与错误映射：

- `raw`：没有修复项，正常打开或创建成功返回 `CLEAN`。
- `vdi`：固定盘块表恒等映射、UUID 缺失或清零、基础盘 linkage 清除，以及 journal 恢复和未提交尾部恢复，统一走同一检查/修复路径；`blocks_allocated` 不一致在载入块表阶段失败并归 `LAYOUT_ERROR + UNREPAIRABLE`。
- `vmdk`：普通打开始终执行 CHECK 检测；单副本 GD/GT 损坏可修复并返回 `LAYOUT_ERROR + REPAIRABLE`，双副本损坏、冲突或结构错误返回 `LAYOUT_ERROR + UNREPAIRABLE`；父链只读不修复。
- `qcow2`：可修复的 refcount 泄漏或过度引用在不带 `SAFE_REPAIR` 时返回 `LAYOUT_ERROR + REPAIRABLE`，`READ_ONLY | SAFE_REPAIR` 返回 `UNSUPPORTED + REPAIRABLE`，可写 `SAFE_REPAIR` 修复后返回 `OK + CLEAN`；under-count 和结构损坏返回 `LAYOUT_ERROR + UNREPAIRABLE`；父盘泄漏不修复，顶层打开归 `UNREPAIRABLE`；仍不执行 `qemu-img check -r all` 式重建。

## 5. 命名与加载

### 5.1 格式名

格式名只允许 `[a-z0-9][a-z0-9_-]*`，长度上限为 `MKFS_FORMAT_NAME_MAX`（当前 `64`）。加载前把大写字母转为小写。含 `/`、`\`、`.`、空格、为空或超长的名字返回 `IMG_STATUS_INVALID_ARGUMENT`，不拼接路径。

### 5.2 插件文件名与目录

插件固定命名：

- Windows：`yumedisk-img.<format>.dll`
- Linux：`yumedisk-img.<format>.so`

加载目录固定为可执行文件所在目录，不搜索当前工作目录、`PATH` 或 `LD_LIBRARY_PATH`。

Windows 使用 `LoadLibraryExW` 和 `LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS`；Linux 使用绝对路径 `dlopen`。加载器负责在 `img_instance` 关闭后卸载对应模块，打开失败或未被选中的候选模块在流程结束时卸载。

### 5.3 显式选择

`--format <name>` 只加载可执行文件同目录的 `yumedisk-img.<name>.dll/.so`，不扫描其他插件，也不读取其他插件的扩展名声明。目标文件不存在、加载失败、入口缺失、ABI 不匹配、结构大小不匹配、扩展名声明非法或 `open` 失败分别返回对应状态。

### 5.4 `AUTO` 选择

未传 `--format` 或传 `--format auto` 时：

1. 扫描可执行文件同目录中符合 `yumedisk-img.<name>.dll/.so` 且 `<name>` 合法的全部文件，忽略其他文件。
2. 同时加载全部候选模块，并校验 ABI、结构大小和扩展名声明。任一候选加载或校验失败，直接返回该候选的错误，不进入扩展名匹配。
3. 用成功加载的插件建立“扩展名 → 插件”表；两个插件声明同一扩展名时返回 `IMG_STATUS_PLUGIN_EXTENSION_CONFLICT`，不按文件顺序挑选。
4. 取目标路径最后一个 `.` 后的部分并转小写，与扩展名表精确匹配。目标路径无后缀（没有 `.` 或最后一个 `.` 后无字符）时选择格式名为 `raw` 的插件；目录中没有 `raw` 插件或扩展名没有匹配返回 `IMG_STATUS_PLUGIN_NO_MATCH`，错误文本提示使用 `--format <name>`。
5. 恰好匹配一个插件时只调用该插件的 `open`；不逐个调用未匹配插件的 `open`，不读取文件内容探测格式。
6. 匹配和打开期间保持候选模块存活；选定后卸载未选中模块，选中的模块保持到 `img_instance` 关闭。

## 6. 编写第三方插件

第三方插件只需包含 `mkfs/include/img/` 的公开头，不链接 `mkfs` 内部库，也不需要修改或重新编译 `yumedisk-mkfs`。

规则：

- 插件文件命名为 `yumedisk-img.<format>.dll/.so`，放在 `yumedisk-mkfs` 同目录。
- 导出一个 `yumedisk_img_plugin_entry`，返回模块生命周期内有效的描述结构。
- `open` 返回的 `img_instance` 填好管理回调 `resize` / `image_state` / `close` 和嵌入的标准 `byteio`（`abi_version = 1`、`struct_size = sizeof(byteio)`、四个回调完整），`io.size_bytes` 是唯一容量字段；`out_result` 填好 `image_state`（失败或 `REPAIRABLE` 时不返回有效 `img_instance`）。
- 插件入口检查 `out_result` 非空且 `struct_size == sizeof(img_open_result)`，先把 `image_state` 置为 `UNKNOWN`，再按状态矩阵填写。
- 插件自己打开、定位、读写、截断、刷盘和关闭自己的文件；`byteio` 只暴露逻辑磁盘四个操作，`img_instance` 只承担实例管理，字节操作直接调用 `byteio_*`。不带 `SAFE_REPAIR` 的 `open` 不写文件，包括打开期的恢复和规范化动作；可写 `SAFE_REPAIR` 修复完成后执行持久化屏障再返回成功。
- 不跨导出边界传递 `FILE*`、C++ 对象、STL 容器、异常或由一侧分配、另一侧释放的内存；缓冲区由调用方提供，插件只在调用期间使用。
- C++ 插件可以在模块内部使用类、标准库和异常，但必须在导出函数内捕获全部异常并转换为 `img_status`；异常不得穿过 C ABI。
- C 与 C++ 插件使用同一份头、同一入口符号和同一套结构布局，加载路径不按实现语言区分。

最小 C 插件骨架：

```c
#include <img/img_plugin.h>

static img_status my_open(
    const img_open_request* request,
    img_instance* out_instance,
    img_open_result* out_result)
{
    if ((out_result == NULL) ||
        (out_result->struct_size != (uint32_t)sizeof(*out_result))) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    out_result->image_state = IMG_IMAGE_STATE_UNKNOWN;
    /* open request->path, build plugin context, fill out_instance and embedded byteio */
    out_result->image_state = IMG_IMAGE_STATE_CLEAN;
    return IMG_STATUS_OK;
}

static const char* const MY_EXTENSIONS[] = { ".myformat" };

static const img_plugin_desc MY_DESC = {
    IMG_PLUGIN_ABI_VERSION,
    (uint32_t)sizeof(img_plugin_desc),
    MY_EXTENSIONS,
    1U,
    0U,
    my_open
};

IMG_PLUGIN_ENTRY const img_plugin_desc* yumedisk_img_plugin_entry(void)
{
    return &MY_DESC;
}
```

<!-- sdk:end -->

## 7. 仓内接入方

- `mkfs/src/loader/` 实现格式名检查、动态加载、ABI 校验、扩展名匹配和模块生命周期管理。
- `mkfs/formats/raw/` 产出 `yumedisk-img.raw.dll/.so`，声明 `.img` 和 `.raw`；没有修复项，正常打开或创建成功返回 `CLEAN`。
- `mkfs/formats/vdi/` 产出 `yumedisk-img.vdi.dll/.so`，声明 `.vdi`；打开支持 `NORMAL` / `FIXED` / `DIFF` 类型，`DIFF` 盘按子盘同目录 `.vdi` 文件匹配父盘链，公开 `img_open_request` 仍只创建基础盘；安全修复项与 journal/未提交尾部恢复统一为检查/修复单一路径，只写盘于可写 `SAFE_REPAIR`；VDI 专项行为和限制见 [VDI 插件](../projects/mkfs/vdi.md)。
- `mkfs/formats/vmdk/` 产出 `yumedisk-img.vmdk.dll/.so`，声明 `.vmdk`；公开 `open` 默认创建 `monolithicSparse` 基础盘，自动识别打开 `monolithicSparse`、`monolithicFlat`、`twoGbMaxExtentSparse`、`twoGbMaxExtentFlat` 四种基础盘和父子差分盘（hint/CID 与 VirtualBox DDB UUID 两条父链、只读父盘与 COW；子盘创建走插件内部 API）；普通打开执行 CHECK 检测并返回 `REPAIRABLE` / `UNREPAIRABLE`，可写 `SAFE_REPAIR` 执行可证明的单副本 GD/GT 修复，split sparse 先预检全部 extent，父链只读不修复；内部选项 opt-in 的 `zeroed_grain`（version 2/GTE=1，默认创建仍为 version 1/flags 0x3 以兼容 VirtualBox 7.2）；公开 `img_instance_resize` 支持 `monolithicSparse`/`monolithicFlat` 基础盘 grow/shrink，差分盘与 split 类型尺寸变化返回 `UNSUPPORTED`；discard 与 compact 是插件内部 `vmdk_api.h` 能力（仅 sparse / `monolithicSparse`），不进入公开 SDK；`streamOptimized`、COWD/`vmfsSparse`、seSparse、设备/RDM 等明确拒绝；行为与限制见 [VMDK 插件](../projects/mkfs/vmdk.md)。
- `mkfs/formats/qcow2/` 产出 `yumedisk-img.qcow2.dll/.so`，声明 `.qcow2`；公开 `open` 默认创建 v3 standalone 基础盘（默认 64 KiB cluster、16-bit refcount、112 字节 header 与显式 END 扩展），支持严格元数据/refcount 校验、泄漏/过度引用检测与可写 `SAFE_REPAIR` 受限 refcount 修复（等价 `qemu-img check -r leaks` 的 over-reference 下调；不带 `SAFE_REPAIR` 返回 `LAYOUT_ERROR + REPAIRABLE`，只读组合返回 `UNSUPPORTED + REPAIRABLE`；under-count/结构损坏和父盘泄漏归 `UNREPAIRABLE`）、未分配读零、写入分配、部分写/跨 cluster 写、zero cluster、共享 cluster 与 L2 表 COW、`fill_range`、`flush`、只读打开和 standalone 基础盘 `resize` grow/shrink；阶段 3 支持以镜像目录为根的受限相对路径 backing 链（只读父盘、v3 QCOW2 多级链或 raw 父盘、深度上限 16、环/重复检测、读取回退与部分写 COW、zero/discard 隔离父盘，backing 镜像 `resize` 返回 `UNSUPPORTED`），外部快照 overlay 通过插件内部 `api.h` 创建选项生成，不进入公开 SDK；v1/v2、backing 缺/未知格式、快照、bitmap、压缩、加密、extL2、external data、lazy/dirty/corrupt 等明确拒绝；行为与限制见 [QCOW2 插件](../projects/mkfs/qcow2.md)。
- `windows/host-media/` 的 `OtherFmtFileMedia` 管理应用层已打开的单盘 `ImgInstance` 实例和模块存活守卫，直接透传嵌入的插件 ByteIO，并在 `img_instance.close` 之后才释放模块存活守卫；它不发现、不加载、不校验插件，也不在宿主机逐笔转发读写。
- `windows/img-host/`（crate `img_host`）是 `rust-cli` 和 `tauri-client` 共用的应用层格式注册表。它扫描可执行文件同目录的 `yumedisk-img.<format>.dll`，跳过 `raw` 插件文件，不调用 `LoadLibrary`，内置 `raw` 固定使用 `RawFileMedia`。坏插件和扩展名冲突记录到 `load_errors()` 后跳过，不阻塞其他插件；冲突时按文件名排序保留先加载者。它公开 `ImageState`（`Unknown` / `Clean` / `Repairable` / `Unrepairable`）和带 `repair` 标志的 `open_existing`，`ImgHostError::PluginOpenFailed` / `InvalidImage` 携带 `image_state` 并在错误文本中写出；默认不传 `SAFE_REPAIR`，`rust-cli` 的 `file ... repair=true` 与 `tauri-client` 挂载确认修复路径会显式传 `repair=true`，`server` 维持不修复。格式匹配规则：basename 最后一个扩展名小写化，`.img`、`.raw` 或无后缀（包括点后无字符）匹配内置 `raw`，其他后缀按已加载插件声明的扩展名匹配，未知后缀不匹配；显式格式名的创建只接受已加载插件（`MUST_CREATE`），`raw` 新文件创建由宿主现有逻辑负责。插件 `open` 按插件加互斥；模块由注册表和 `OtherFmtFileMedia` 共同持有，最后一个使用者释放时才卸载。
- `server/internal/imgplugin/` 使用 ABI 2，公开 `ImageState` 和 `OpenError{status, image_state}`，打开失败时错误文本保留 `image_state`；通过 `img_instance` 嵌入的 ByteIO 执行读写和 flush，按 ByteIO 精确状态映射到 `storage` 错误，当前只传 `OPEN_EXISTING` 打开已有镜像，不自动带 `SAFE_REPAIR`，`Repairable` 只作为错误状态返回给上层。
- `mkfs/tests/` 包含 C 和 C++ 测试插件、加载器测试、逻辑磁盘与 `resize` 测试，以及 VDI / VMDK / QCOW2 专项测试。
