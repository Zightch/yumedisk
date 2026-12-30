# img-sdk

本文档描述 `mkfs` 公开 SDK：插件对上提供的逻辑磁盘 `img_io`、状态码，以及 `mkfs` 加载格式插件使用的版本化 C ABI。

固定结构是：

```text
yumedisk-mkfs
  -> loader
  -> yumedisk-img.<format>.dll/.so
  -> img_io
  -> 插件自己持有的文件对象（FILE* / OS 句柄）
```

插件自己打开和操作主文件、父盘、分段文件等底层文件，对上层只呈现一个从 `0` 开始的连续逻辑磁盘。公开面只包含 `img_io` 操作和插件加载所需的最小 ABI，不包含格式枚举、格式专项接口或宿主回调表。

## 1. 公开头文件

公开头文件位于 `mkfs/include/img/`，第三方插件只需要这一目录和一个 C11 或 C++ 编译器。

| 头文件 | 内容 |
| --- | --- |
| `img_status.h` | `img_status` 返回码与内联 `img_status_string` |
| `img_io.h` | `img_io` 结构体与内联访问函数 |
| `img_plugin.h` | 插件入口、描述结构、打开参数、打开标志、打开结果、镜像状态和导出宏 |

三个头文件都带 `extern "C"` 保护，C 和 C++ 看到相同的结构体布局、函数指针类型和枚举值。公开访问函数以头文件内联方式实现，不依赖额外运行时库。

## 2. 逻辑磁盘 `img_io`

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

| 函数 | 行为 |
| --- | --- |
| `img_io_read_at(io, offset, data, length)` | 校验范围后调用 `read_at` |
| `img_io_write_at(io, offset, data, length)` | 校验范围后调用 `write_at` |
| `img_io_fill_range(io, offset, length, value)` | 校验范围后调用 `fill_range` |
| `img_io_resize(io, size_bytes)` | 调用 `resize`，把逻辑容量设置为绝对目标值 |
| `img_io_flush(io)` | 调用 `flush`，作为持久化屏障 |
| `img_io_close(io)` | 调用 `close` 释放插件上下文和文件句柄 |

对象由插件在 `open` 中创建，`close` 释放插件分配的全部内存和 OS 句柄；上层不释放插件分配的内存。

### 2.1 范围语义

- 合法访问区间是 `[0, size_bytes)`。
- `read_at`、`write_at`、`fill_range` 在公开调用入口校验范围；越界返回 `IMG_STATUS_INVALID_ARGUMENT`。
- `write_at` 不因越界而扩容。
- `length == 0` 且 `offset <= size_bytes` 返回成功。
- `fill_range` 按字节值填充，不限定为清零。
- `size_bytes` 由插件维护；`resize` 成功后立即更新。

### 2.2 `resize` 语义

`img_io_resize(target_size)` 调整逻辑盘容量，不向上层表示底层文件截断或扩展：

- 成功后 `size_bytes` 更新为目标值，旧区间 `[0, min(old, new))` 保持不变。
- 扩容新增区间默认读零；插件可以不立即分配物理块。
- 缩容丢弃新区间之外的数据。
- 不满足格式块大小、布局偏移或分段约束时返回错误；失败时逻辑容量和已有数据保持不变。
- 底层文件的截断、扩展、块表更新和分段增删由插件完成，`mkfs` 不接触这些细节。

### 2.3 `flush` 与 `close`

`flush` 是持久化屏障：返回成功前，插件必须把该逻辑盘此前写入的全部可写底层文件提交到持久介质。只刷新用户态缓冲不满足契约。`close` 不代替 `flush`。

`close` 释放插件内存和文件句柄，之后上层不再使用该 `img_io`。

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

加载器先检查入口、`abi_version`、`struct_size` 和 `open`，再校验扩展名声明。ABI 版本不匹配时加载器直接返回 `IMG_STATUS_PLUGIN_ABI_VERSION_MISMATCH`，不按 ABI 1 兼容打开；`windows/img-host` 和 `server/internal/imgplugin` 同样只接受 ABI 2，旧插件直接报版本不匹配。扩展名只允许 `[a-z0-9_-]` 且以 `.` 开头，长度不超过 `IMG_PLUGIN_EXTENSION_MAX`，同一插件内不能重复。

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
    img_io* out_io,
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

`out_result` 是必填参数。插件入口先把 `image_state` 置为 `IMG_IMAGE_STATE_UNKNOWN`，再按本次打开结果填写；状态只由本次 `open` 通过 `out_result` 返回，不存在独立的检查 API，也不缓存上一次打开结果。应用打开成功时直接使用返回的 `img_io`，打开失败时不保留句柄。

打开策略：

- `OPEN_EXISTING`：只打开已有文件；文件不存在返回 `NOT_FOUND`。
- `ALLOW_CREATE`：文件存在则打开，不存在则按 `create_size_bytes` 创建。
- `MUST_CREATE`：要求新建；文件已存在返回 `ALREADY_EXISTS`。
- `READ_ONLY`：只读打开；写入、填充和 `resize` 返回 `UNSUPPORTED`；成功打开本身返回 `OK` 和有效 `img_io`。
- `SAFE_REPAIR`：允许插件在可写打开已有镜像时执行其格式定义的安全修复。不带 `SAFE_REPAIR` 的打开不写文件，包括 VDI journal 重放/回滚、未提交尾部截断等所有打开期恢复和规范化动作；检测到可修复项时只返回 `LAYOUT_ERROR` 和 `REPAIRABLE`，不返回有效 `img_io`。可写 `SAFE_REPAIR` 完成修复并 `flush` 后返回 `OK` 和 `CLEAN`；对干净镜像是 no-op。`SAFE_REPAIR` 不改变既有 `img_status` 枚举值。

组合约束：

- `MUST_CREATE` 不能与 `OPEN_EXISTING`、`ALLOW_CREATE` 或 `READ_ONLY` 同时出现。
- `ALLOW_CREATE` 不能与 `OPEN_EXISTING` 同时出现。
- 未带任何创建标志时按 `OPEN_EXISTING` 处理。
- `MUST_CREATE | SAFE_REPAIR` 对所有插件统一返回 `UNSUPPORTED` 和 `UNKNOWN`，不创建文件；第一方插件由 `mkfs/formats/common/file_ops.c` 的 `validate_open_flags` 统一检查，插件自身不重复判断。

`MUST_CREATE` 必须排他创建，不能在检查存在性后以截断方式打开。宿主不能根据一次路径检查判断文件归属，插件报错时不得自行按该路径删除文件。

打开成功时插件填充 `out_io`、填写 `out_result` 并返回 `IMG_STATUS_OK`。失败时返回错误状态，不留下半开句柄，也不要求上层调用 `close`。父盘或任一分段缺失、格式版本不支持、已有文件与 `MUST_CREATE` 冲突都在 `open` 返回错误。

### 4.4 状态与返回码矩阵

下表适用于所有插件，包括 `raw`：

| 打开条件与镜像情况 | `open` 返回 | `image_state` | 写入与句柄 |
| --- | --- | --- | --- |
| 镜像干净，打开或创建成功（含带 `SAFE_REPAIR`、`READ_ONLY` 的合法 flags） | `OK` | `CLEAN` | 返回有效 `img_io`；`SAFE_REPAIR` 不执行修复；`READ_ONLY` 打开后的写、`fill_range`、`resize` 由插件按既有规则拒绝 |
| 存在可安全修复项，不带 `SAFE_REPAIR`（可写或只读打开） | `LAYOUT_ERROR` | `REPAIRABLE` | 不写盘，不返回有效 `img_io` |
| 存在可安全修复项，可写且带 `SAFE_REPAIR` | `OK` | `CLEAN` | 完成该插件定义的安全修复并 `flush`，返回有效 `img_io` |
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

Windows 使用 `LoadLibraryExW` 和 `LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS`；Linux 使用绝对路径 `dlopen`。加载器负责在 `img_io` 关闭后卸载对应模块，打开失败或未被选中的候选模块在流程结束时卸载。

### 5.3 显式选择

`--format <name>` 只加载可执行文件同目录的 `yumedisk-img.<name>.dll/.so`，不扫描其他插件，也不读取其他插件的扩展名声明。目标文件不存在、加载失败、入口缺失、ABI 不匹配、结构大小不匹配、扩展名声明非法或 `open` 失败分别返回对应状态。

### 5.4 `AUTO` 选择

未传 `--format` 或传 `--format auto` 时：

1. 扫描可执行文件同目录中符合 `yumedisk-img.<name>.dll/.so` 且 `<name>` 合法的全部文件，忽略其他文件。
2. 同时加载全部候选模块，并校验 ABI、结构大小和扩展名声明。任一候选加载或校验失败，直接返回该候选的错误，不进入扩展名匹配。
3. 用成功加载的插件建立“扩展名 → 插件”表；两个插件声明同一扩展名时返回 `IMG_STATUS_PLUGIN_EXTENSION_CONFLICT`，不按文件顺序挑选。
4. 取目标路径最后一个 `.` 后的部分并转小写，与扩展名表精确匹配。目标路径无后缀（没有 `.` 或最后一个 `.` 后无字符）时选择格式名为 `raw` 的插件；目录中没有 `raw` 插件或扩展名没有匹配返回 `IMG_STATUS_PLUGIN_NO_MATCH`，错误文本提示使用 `--format <name>`。
5. 恰好匹配一个插件时只调用该插件的 `open`；不逐个调用未匹配插件的 `open`，不读取文件内容探测格式。
6. 匹配和打开期间保持候选模块存活；选定后卸载未选中模块，选中的模块保持到 `img_io` 关闭。

## 6. 编写第三方插件

第三方插件只需包含 `mkfs/include/img/` 的公开头，不链接 `mkfs` 内部库，也不需要修改或重新编译 `yumedisk-mkfs`。

规则：

- 插件文件命名为 `yumedisk-img.<format>.dll/.so`，放在 `yumedisk-mkfs` 同目录。
- 导出一个 `yumedisk_img_plugin_entry`，返回模块生命周期内有效的描述结构。
- `open` 返回的 `img_io` 填好六个函数指针和 `size_bytes`；`out_result` 填好 `image_state`（失败或 `REPAIRABLE` 时不返回有效 `img_io`）。
- 插件入口检查 `out_result` 非空且 `struct_size == sizeof(img_open_result)`，先把 `image_state` 置为 `UNKNOWN`，再按状态矩阵填写。
- 插件自己打开、定位、读写、截断、刷盘和关闭自己的文件；`img_io` 只暴露逻辑磁盘。不带 `SAFE_REPAIR` 的 `open` 不写文件，包括打开期的恢复和规范化动作；可写 `SAFE_REPAIR` 修复完成后执行持久化屏障再返回成功。
- 不跨导出边界传递 `FILE*`、C++ 对象、STL 容器、异常或由一侧分配、另一侧释放的内存；缓冲区由调用方提供，插件只在调用期间使用。
- C++ 插件可以在模块内部使用类、标准库和异常，但必须在导出函数内捕获全部异常并转换为 `img_status`；异常不得穿过 C ABI。
- C 与 C++ 插件使用同一份头、同一入口符号和同一套结构布局，加载路径不按实现语言区分。

最小 C 插件骨架：

```c
#include <img/img_plugin.h>

static img_status my_open(
    const img_open_request* request,
    img_io* out_io,
    img_open_result* out_result)
{
    if ((out_result == NULL) ||
        (out_result->struct_size != (uint32_t)sizeof(*out_result))) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    out_result->image_state = IMG_IMAGE_STATE_UNKNOWN;
    /* open request->path, build plugin context, fill out_io */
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

## 7. 仓内接入方

- `mkfs/src/loader/` 实现格式名检查、动态加载、ABI 校验、扩展名匹配和模块生命周期管理。
- `mkfs/formats/raw/` 产出 `yumedisk-img.raw.dll/.so`，声明 `.img` 和 `.raw`；没有修复项，正常打开或创建成功返回 `CLEAN`。
- `mkfs/formats/vdi/` 产出 `yumedisk-img.vdi.dll/.so`，声明 `.vdi`；打开支持 `NORMAL` / `FIXED` / `DIFF` 类型，`DIFF` 盘按子盘同目录 `.vdi` 文件匹配父盘链，公开 `img_open_request` 仍只创建基础盘；安全修复项与 journal/未提交尾部恢复统一为检查/修复单一路径，只写盘于可写 `SAFE_REPAIR`；VDI 专项行为和限制见 [VDI 插件](../projects/mkfs/vdi.md)。
- `mkfs/formats/vmdk/` 产出 `yumedisk-img.vmdk.dll/.so`，声明 `.vmdk`；公开 `open` 默认创建 `monolithicSparse` 基础盘，自动识别打开 `monolithicSparse`、`monolithicFlat`、`twoGbMaxExtentSparse`、`twoGbMaxExtentFlat` 四种基础盘和父子差分盘（hint/CID 与 VirtualBox DDB UUID 两条父链、只读父盘与 COW；子盘创建走插件内部 API）；普通打开执行 CHECK 检测并返回 `REPAIRABLE` / `UNREPAIRABLE`，可写 `SAFE_REPAIR` 执行可证明的单副本 GD/GT 修复，split sparse 先预检全部 extent，父链只读不修复；内部选项 opt-in 的 `zeroed_grain`（version 2/GTE=1，默认创建仍为 version 1/flags 0x3 以兼容 VirtualBox 7.2）；公开 `img_io.resize` 支持 `monolithicSparse`/`monolithicFlat` 基础盘 grow/shrink，差分盘与 split 类型尺寸变化返回 `UNSUPPORTED`；discard 与 compact 是插件内部 `vmdk_api.h` 能力（仅 sparse / `monolithicSparse`），不进入公开 SDK；`streamOptimized`、COWD/`vmfsSparse`、seSparse、设备/RDM 等明确拒绝；行为与限制见 [VMDK 插件](../projects/mkfs/vmdk.md)。
- `mkfs/formats/qcow2/` 产出 `yumedisk-img.qcow2.dll/.so`，声明 `.qcow2`；公开 `open` 默认创建 v3 standalone 基础盘（默认 64 KiB cluster、16-bit refcount、112 字节 header 与显式 END 扩展），支持严格元数据/refcount 校验、泄漏/过度引用检测与可写 `SAFE_REPAIR` 受限 refcount 修复（等价 `qemu-img check -r leaks` 的 over-reference 下调；不带 `SAFE_REPAIR` 返回 `LAYOUT_ERROR + REPAIRABLE`，只读组合返回 `UNSUPPORTED + REPAIRABLE`；under-count/结构损坏和父盘泄漏归 `UNREPAIRABLE`）、未分配读零、写入分配、部分写/跨 cluster 写、zero cluster、共享 cluster 与 L2 表 COW、`fill_range`、`flush`、只读打开和 standalone 基础盘 `resize` grow/shrink；阶段 3 支持以镜像目录为根的受限相对路径 backing 链（只读父盘、v3 QCOW2 多级链或 raw 父盘、深度上限 16、环/重复检测、读取回退与部分写 COW、zero/discard 隔离父盘，backing 镜像 `resize` 返回 `UNSUPPORTED`），外部快照 overlay 通过插件内部 `api.h` 创建选项生成，不进入公开 SDK；v1/v2、backing 缺/未知格式、快照、bitmap、压缩、加密、extL2、external data、lazy/dirty/corrupt 等明确拒绝；行为与限制见 [QCOW2 插件](../projects/mkfs/qcow2.md)。
- `windows/host-media/` 的 `OtherFmtFileMedia` 封装应用层已经打开的 `img_io`，串行调用插件回调，并在 `img_io.close` 之后才释放模块存活守卫；它不发现、不加载、不校验插件。
- `windows/img-host/`（crate `img_host`）是 `rust-cli` 和 `tauri-client` 共用的应用层格式注册表。它扫描可执行文件同目录的 `yumedisk-img.<format>.dll`，跳过 `raw` 插件文件，不调用 `LoadLibrary`，内置 `raw` 固定使用 `RawFileMedia`。坏插件和扩展名冲突记录到 `load_errors()` 后跳过，不阻塞其他插件；冲突时按文件名排序保留先加载者。它公开 `ImageState`（`Unknown` / `Clean` / `Repairable` / `Unrepairable`），`ImgHostError::PluginOpenFailed` 和 `ImgHostError::InvalidImage` 携带 `image_state` 并在错误文本中写出；当前不会自动传 `SAFE_REPAIR`，把 `Repairable` 暴露给上层。格式匹配规则：basename 最后一个扩展名小写化，`.img`、`.raw` 或无后缀（包括点后无字符）匹配内置 `raw`，其他后缀按已加载插件声明的扩展名匹配，未知后缀不匹配；显式格式名的创建只接受已加载插件（`MUST_CREATE`），`raw` 新文件创建由宿主现有逻辑负责。插件 `open` 按插件加互斥；模块由注册表和 `OtherFmtFileMedia` 共同持有，最后一个使用者释放时才卸载。
- `server/internal/imgplugin/` 使用 ABI 2，公开 `ImageState` 和 `OpenError{status, image_state}`，打开失败时错误文本保留 `image_state`；当前只传 `OPEN_EXISTING` 打开已有镜像，不自动带 `SAFE_REPAIR`，`Repairable` 只作为错误状态返回给上层。
- `mkfs/tests/` 包含 C 和 C++ 测试插件、加载器测试、逻辑磁盘与 `resize` 测试，以及 VDI / VMDK / QCOW2 专项测试。
