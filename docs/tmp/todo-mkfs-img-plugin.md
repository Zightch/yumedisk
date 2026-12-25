# mkfs 自包含格式插件 TODO

状态：待实施（2026-12-25）。

本轮把 `mkfs` 改为自包含项目：`imgfmt/` 子项目删除，镜像格式由
`yumedisk-img.<format>.dll/.so` 提供，插件优先使用 C 标准库文件接口打开和操作
自己的文件，并通过 `img_io` 向 `mkfs` 提供逻辑磁盘。本轮 `mkfs` 和第一方 RAW/VDI
插件实际使用 C11 实现；公开 SDK 和 ABI 同时允许第三方插件用 C 或 C++ 实现，
跨边界契约固定为 C 兼容，与实现语言无关。
`docs/tmp/archive/2026-06-19-imgfmt-resource-model/`
的原资源树 / 检查器计划已标为作废，只保留原文追溯。

本轮一次包含全部工作，按“工作内容”的顺序连续推进；只有出现需要用户决定的产品
语义、验收标准变化或外部环境确认时才停下询问。

## 1. 目标要求

- 删除 `imgfmt/` 子项目，不保留其静态库、动态库、`img_file_open` 分发入口、
  格式枚举或测试程序。
- `mkfs` 独立构建并产出：
  - `yumedisk-mkfs` 可执行文件；
  - `yumedisk-img.raw.dll`（Windows）或 `yumedisk-img.raw.so`（Linux）；
  - `yumedisk-img.vdi.dll`（Windows）或 `yumedisk-img.vdi.so`（Linux）。
- 可执行文件不链接任何格式插件，也不包含 `raw`、`vdi` 等格式名分支；移除插件文件
  后，帮助等不涉及格式的功能仍可运行，请求格式时返回明确的插件找不到错误。
- 第三方格式按同一约定产出 `yumedisk-img.<format>.dll/.so`，只依赖公开 SDK 即可
  被 `mkfs` 加载，不需要修改或重新编译 `mkfs`。
- `mkfs` 和第一方 `RAW` / `VDI` 插件本轮继续保持 C 语言（C11）实现；公开 SDK 同时
  支持 C 和 C++ 第三方插件，两者只使用同一份 C 兼容 SDK 和同一套二进制 ABI。
  C 与 C++ 实现的插件可以同时加载，不按实现语言区分接口或加载路径。
- `mkfs` 支持两种格式选择方式：
  - 显式 `--format <name>`：按固定命名约定加载 `yumedisk-img.<name>.dll/.so`；
  - 未传 `--format` 或传 `--format auto`：同时加载插件目录中全部符合命名约定的
    插件，读取各插件描述里声明的扩展名，与目标路径的扩展名匹配，只对唯一匹配的
    插件调用 `open`。不按插件逐个调用 `open` 去试，也不读取文件内容判断格式。
- 不维护格式白名单或格式枚举；找不到文件、动态加载失败、缺少入口、ABI 不匹配、
  扩展名无匹配或冲突、插件 `open` 失败分别返回可区分的错误。
- 每个插件自己处理：
  - 主文件、父盘、子盘、分段文件等多文件布局；
  - 文件对象的打开、随机读写、截断、刷盘和关闭，优先使用 C 标准库文件接口
    （`stdio.h` / `FILE`），标准库缺少的动作才由私有薄封装补足；
  - 格式元数据、块映射、日志和安全修复；
  - 对上层只呈现一个连续的逻辑磁盘。
- Windows 和 Linux 共用同一份 C 源码形式的插件文件操作代码；标准库无法直接表达的
  动作集中在 `mkfs/formats/common/` 的最薄封装中，不维护两套平台文件实现。跨平台
  通过交叉编译或在目标平台编译同一份 C 源码产出 `.dll` / `.so`。
- `img_io` 是插件提供给上层的逻辑磁盘对象，提供 `size_bytes`、`read_at`、
  `write_at`、`fill_range`、`resize`、`flush`、`close`。`resize` 调整逻辑盘容量，
  不向上层表示底层文件的截断或扩展。
- 本轮只迁移现有的 `RAW` 和 `VDI` 能力，不新增 `VMDK`、`VHD`、`VHDX`、`QCOW2`
  格式实现。
- 现有 `mkfs` 功能保持可用：GPT/MBR 分区表、FAT16/FAT32/exFAT/NTFS 格式化、
  新建与打开已有镜像、VDI 当前已有的打开、创建、修复、UUID、discard、compact
  行为不退化。
- 当前文档主线、公开 SDK 文档和构建说明在代码切换的同一轮更新；归档草案按用户
  要求只标作废、不删除。

## 2. 当前现状

- `imgfmt/` 是独立 C 项目，产出 `imgfmt` 静态库、动态库和测试程序。
- 当前格式边界是“宿主实现回调，`imgfmt` 调用回调”：
  - `img_io` 由程序实现，包含 `read_at`、`write_at`、`fill_range`、`resize`、
    `flush`、`close` 和宿主回调上下文；
  - `img_file` 是 `imgfmt` 对上提供的盘语义对象；
  - `img_file_open` 按 `img_format_kind` 枚举分发 `RAW` 和 `VDI`。
- `mkfs/backend/io/stdio_file.c` 实现了宿主 `img_io`，`mkfs/cmd/main.c` 调用
  `img_file_open`，`mkfs/fs` 和 `mkfs/partition` 依赖 `img_file`。
- `imgfmt/tests/cmd/io_stdio.cpp` 另有一份宿主 `img_io` 实现，测试 shell 和 VDI
  journal 恢复测试依赖它。
- VDI 的 UUID、修复、discard、compact 接口位于 `imgfmt/include/imgfmt/imgfmt_vdi.h`，
  当前外部调用方只有 `mkfs` 的通用打开流程和 `imgfmt/tests`。
- `mkfs` 当前命令行默认 `AUTO`，由 `select_create_file_format` 根据 `.vdi` 扩展名
  选择 VDI，其他情况选择 RAW；`mkfs/cmd/cli.c` 还解析 `auto`、`raw`、`vdi`。
- 旧的 `imgfmt` 资源树 / 检查器草案位于
  `docs/tmp/archive/2026-06-19-imgfmt-resource-model/`，本轮开始时已在归档索引和
  目录 `README.md` 标为作废。
- 当前没有活动的 `docs/tmp/` 待办文档。

## 3. 工作内容

按以下顺序执行。

1. **确定公开 SDK 与插件 ABI。**
   在 `mkfs/include/img/` 定义逻辑磁盘 `img_io`、状态码和插件入口契约。公开面
   只包含 `img_io` 操作和插件加载所需的最小 ABI；不包含 `img_format_kind`、
   `img_file`、格式专项接口、宿主回调接口或 `io_resources` / 资源树。
   公开头同时允许被 C 和 C++ 包含，所有导出入口、结构体和函数指针使用 C ABI。
   同步确定插件出口函数名、版本字段、结构体大小字段、打开参数和错误码。

2. **确定插件命名和加载器。**
   在 `mkfs/src/loader/` 实现格式名检查、文件名拼装、按可执行文件目录加载、
   扩展名声明校验、ABI 校验和模块生命周期管理。加载器不出现具体格式列表，也不
   内置格式名到扩展名的表；所有第一方和第三方插件走同一条路径。实现显式
   `--format <name>` 和自动 `AUTO` 两种选择流程：未传格式或传 `auto` 时扫描并
   同时加载全部候选插件，按描述中的扩展名匹配目标路径，只对唯一匹配的插件调用
   `open`。

3. **迁移第一方 RAW 插件。**
   将 `imgfmt/src/raw/` 移入 `mkfs/formats/raw/`，使用 C 标准库文件接口打开目标
   文件并导出 `img_io`。实现逻辑盘 `resize`：RAW 的逻辑容量与文件长度一致，扩容
   新增区间读零，缩容丢弃尾部；失败时逻辑容量和文件状态保持调整前结果。

4. **迁移第一方 VDI 插件。**
   将 `imgfmt/src/vdi/` 移入 `mkfs/formats/vdi/`，使用 C 标准库文件接口直接操作
   自己打开的文件对象，并导出 `img_io`。保留现有动态盘、固定盘、头与块表解析、
   journal 恢复、safe repair、UUID、discard、compact 的实现和内部测试入口。实现
   VDI 动态盘和固定盘的逻辑容量调整；目标容量不满足格式约束时返回错误且逻辑容量
   不变。

5. **把 C 标准库不足的文件动作收成薄封装。**
   各插件先用 `stdio.h` 的 `fopen` / `fread` / `fwrite` / 定位 / `fflush` /
   `fclose` 等完成文件操作。只在标准 C 无法表达时，在 `mkfs/formats/common/`
   提供只被第一方插件静态复用的最小动作：64 位偏移定位、文件截断、持久化屏障和
   Windows UTF-8 路径转宽字符打开。能由标准 C 直接完成的调用不经过该封装；该工具
   不进入公开 SDK，不作为上层与插件之间的回调接口，也不是第二套文件对象抽象。
   插件内部持有并关闭自己的文件对象或句柄。

6. **改造 `mkfs` 上层调用链。**
   `cmd`、`partition`、`fs` 全部改用新的逻辑磁盘 `img_io`：
   - `cmd` 解析格式名，调用加载器，把插件返回的 `img_io` 交给分区和文件系统层；
   - `partition` 的分区视图保持固定子区间映射，`resize` 返回 `UNSUPPORTED`；
   - `fs` 只调用 `img_io` 的读写、填充、刷盘和容量字段，不接触文件句柄和格式；
   - 删除 `mkfs/backend/io/` 及所有宿主 `img_io` 回调实现；
   - 新建盘容量通过打开参数传入，已有盘打开后由上层的容量调整调用使用 `resize`。

7. **改造 VDI 专项能力的归属。**
   删除公开的 `img_file*` VDI 专项函数签名的可执行文件依赖；将 UUID、修复、
   discard、compact 需要的实现收在 VDI 插件内部，并保留对应测试。`mkfs` 只通过
   通用打开策略请求允许的安全修复；插件无法执行时返回错误。不得把插件内部结构体
   或 VDI 类型放回 `mkfs/include/img/`。

8. **拆分并迁移测试。**
   删除 `imgfmt/tests` 工程和 `io_stdio.cpp`。把 VDI journal 恢复、安全修复、
   UUID、discard、compact 及 RAW/VDI 读写测试迁到 `mkfs/tests` 或格式插件测试目标，
   改为使用真实临时文件和公开插件入口。新增加载器测试和一个只在测试中构建的
   第三方 `yumedisk-img.mock.dll/.so`，验证外部插件不经过白名单即可加载。

9. **删除 `imgfmt/` 并整理构建。**
   删除 `imgfmt/` 目录及其 CMake 入口；`mkfs/CMakeLists.txt` 独立定义可执行文件、
   RAW/VDI 插件、公共 SDK 头文件和测试目标。Windows 和 Linux 的插件输出文件名
   都必须是 `yumedisk-img.<format>.dll/.so`，Linux 目标不保留默认 `lib` 前缀。
   可执行文件与插件输出到同一个安装目录；可执行文件目标不链接任何插件目标。

10. **更新文档与验证记录。**
   删除或改写 `docs/projects/imgfmt/` 中描述旧模型的内容；把仍有效的 VDI 格式
    行为移到 `docs/projects/mkfs/` 下，并重写 `docs/public/img-sdk.md` 为逻辑磁盘
    `img_io` + 插件 ABI 文档。更新 `docs/projects/mkfs/`、`docs/projects/README.md`、
    根 `README.md`、`docs/overview/` 和构建说明中关于 `imgfmt`、`imgfmt-tests`、
    `img_file`、`img_file_open` 的引用。旧归档目录继续保留，不删除；作废标记指向
    本轮新计划。

## 4. 实现细节

### 4.1 公开 `img_io`

- 上层只通过公开函数和 `size_bytes` 访问逻辑磁盘；对象由插件创建，插件在 `close`
  中释放所有内存和 OS 句柄，上层不释放插件分配的内存。
- 所有偏移和长度使用固定宽度无符号整数；合法访问区间为 `[0, size_bytes)`，
  越界读写和填充在公开调用入口返回 `IMG_STATUS_INVALID_ARGUMENT`。
- `write_at` 不因越界而扩容；`fill_range` 按字节值填充，不隐含清零以外的行为。
- `flush` 是持久化屏障：返回成功前，插件要把该逻辑盘此前写入的全部可写底层文件
  提交到持久介质。`close` 不代替 `flush`。
- `resize(target_size_bytes)` 设置绝对逻辑容量：
  - 成功后 `size_bytes` 更新为目标值，旧区间 `[0, min(old, new))` 保持不变；
  - 扩容新增区间默认读零，插件可不立即分配物理块；
  - 缩容丢弃新区间之外的数据；
  - 不满足格式块大小、父盘或分段约束时返回错误，失败不改变 `size_bytes` 和可用数据；
  - 底层文件的截断、扩展、块表更新和分段增删由插件完成，不向 `mkfs` 暴露。
- 公开调用函数以头文件内联方式实现，不保留 `imgfmt` 运行时库。

### 4.2 插件 ABI

- 每个插件导出一个固定名称的 C 入口，使用 `extern "C"` 和统一的调用约定；入口返回
  模块生命周期内有效的描述结构。无论插件和调用方用 C 还是 C++ 实现，这个入口和
  所有公开类型的布局、调用约定、枚举值和结构大小规则完全相同。
- 描述结构开头固定包含 `abi_version` 和 `struct_size`，随后是扩展名声明列表和
  `open` 函数。每个扩展名是插件模块生命周期内有效的 UTF-8 字符串，以小写 `.`
  开头且不含路径分隔符；插件可以声明零个或多个扩展名，零个表示只供显式
  `--format <name>` 使用，不参与 `AUTO`。加载器先检查版本和结构大小，再校验扩展名
  声明，不匹配时在调用 `open` 前返回错误。
- `open` 参数只包含：主路径、打开策略（打开已有、允许创建、必须新建、只读、允许
  安全修复）、新建逻辑盘容量、保留扩展字段。路径使用 UTF-8；Windows 插件通过
  `formats/common` 的薄封装转为宽字符路径打开，其他插件代码不直接出现平台宽字符
  分支。
- 插件打开成功返回可用的 `img_io`；失败时不得留下半开句柄或要求上层调用 `close`。
  父盘或任一分段缺失、格式版本不支持、已有文件与 `must-create` 冲突均在 `open`
  返回错误。
- 不跨 DLL/SO 边界传递 `FILE*`、C++ 对象、STL 容器、异常、语言运行时分配的可变长
  对象或由一侧分配、另一侧释放的内存。C++ 第三方插件可在模块内部使用类、标准库和
  异常，但必须在导出函数内捕获所有异常并转换为 `img_status`；第一方 C 插件不引入
  C++ 依赖。缓冲区由调用方提供，插件只在调用期间使用。
- 加载器保持插件模块存活到已打开的逻辑盘全部关闭之后；加载器不依赖执行文件之外的
  系统搜索路径。

### 4.3 命名与加载

- 格式名只允许 `[a-z0-9][a-z0-9_-]*`（长度上限由加载器常量给出），加载前转为小写。
  含路径分隔符、`.` 或其他字符的名字直接返回 `INVALID_ARGUMENT`，防止拼出任意路径。
- 显式 `--format vdi` 固定查找可执行文件同目录的 `yumedisk-img.vdi.dll`
  （Windows）或 `yumedisk-img.vdi.so`（Linux），只加载这个文件，不扫描其他插件。
- 未传 `--format` 或传 `--format auto` 时进入 `AUTO`：
  - 扫描可执行文件同目录中文件名符合 `yumedisk-img.<name>.dll`（Windows）或
    `yumedisk-img.<name>.so`（Linux）且 `<name>` 合法的全部文件，忽略其他文件；
  - 同时加载全部候选模块并校验 ABI 与扩展名声明。任一候选加载或校验失败，直接
    返回该候选的错误，不进入扩展名匹配；
  - 用成功加载的插件描述建立“扩展名 → 插件”表。两个插件声明同一扩展名时返回
    冲突错误，不按文件顺序挑选；
  - 取目标路径最后一个 `.` 后的部分作为扩展名并转小写，与表中的小写扩展名精确
    匹配。无扩展名或没有匹配时返回错误；恰好一个匹配时只调用该插件的 `open`，
    不调用未匹配插件，也不读取文件内容探测格式；多个插件匹配同一扩展名已在建表时
    返回冲突。
  - 匹配和打开期间保持候选模块存活，选定后卸载未选中的模块；选中的模块保持到
    `img_io` 关闭，打开失败时同样释放模块。
- 自动模式不回退到 `RAW` 或任何内置格式；无匹配时提示使用 `--format <name>` 指定
  插件。显式模式不读取其他插件的扩展名声明。
- 动态加载使用绝对路径和安全的加载方式：Windows 使用
  `LoadLibraryExW(..., LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_APPLICATION_DIR)`
  或等价的固定目录加载方式；Linux 使用 `dlopen` 绝对路径。不得通过当前工作目录、
  `PATH` 或 `LD_LIBRARY_PATH` 查找插件。
- 错误至少区分：格式名非法、插件文件不存在、动态加载失败、入口符号缺失、
  ABI 版本或结构大小不匹配、扩展名声明非法、扩展名无匹配、扩展名冲突、插件
  `open` 返回的业务错误。错误文本写实际尝试的文件名或插件返回的状态，不模糊地说
  “无法打开镜像”。

### 4.4 插件内部

- 第一方插件优先使用 C 标准库文件接口（`stdio.h` / `FILE`）完成打开、定位、读写
  和缓冲刷新；只有 64 位偏移定位、截断、持久化屏障、Windows UTF-8 宽路径打开等
  标准库缺少的动作调用 `formats/common` 的薄封装。`formats/common` 不向 SDK 导出，
  也不接受上层传下来的回调表；标准库能直接完成的调用不再包一层同名函数。
- Windows 和 Linux 插件使用同一份格式代码和文件操作代码；平台差异只出现在
  `formats/common` 的少数条件编译中，格式插件本身不维护平台分支。跨平台使用同一份
  源码在目标平台编译或交叉编译即可。
- `formats/common` 只封装标准 C 缺失的动作，例如 64 位偏移定位（`fseeko` /
  `_fseeki64`）、文件截断（`ftruncate` / `SetEndOfFile`）、持久化屏障（`fsync` /
  `FlushFileBuffers`）和 Windows UTF-8 宽路径打开（`_wfopen` 或 `CreateFileW`
  转 `FILE*`）；其他打开、定位、读写和缓冲刷新直接使用 `stdio.h`。
- 插件统一处理多文件布局：对外提供从 0 开始的连续逻辑磁盘，内部把逻辑偏移映射到
  主文件、分段文件或只读父盘。父盘只读，任何写入都落在当前子盘；打开失败时不能
  继续向上返回可写对象。
- `RAW` 迁移为最小实现：单文件、逻辑大小、读写、填充、逻辑 `resize`、刷盘、关闭。
  插件描述中声明 `.img` 和 `.raw` 扩展名，用于 `AUTO` 匹配。
- `VDI` 保留现有内部模块划分；原 `img_io` 回调参数改为插件持有的内部文件对象。
  `VDI` 的 `resize` 更新逻辑容量和头信息；动态盘按需分配或释放块，固定盘同步调整
  尾部块和底层文件长度。目标容量不满足格式约束时返回 `UNSUPPORTED` 或
  `INVALID_ARGUMENT`，不改变逻辑容量或已有数据。插件描述中声明 `.vdi` 扩展名。
- 扩展名到格式的对应只写在各自插件的描述里；加载器和 `mkfs/cmd/` 不出现
  `.img`、`.raw`、`.vdi` 等扩展名常量。
- 插件内部不得通过全局可变状态保存文件对象、文件句柄或块表；一个打开的逻辑盘由
  一个上下文持有。

### 4.5 构建与目录

目标目录结构固定为：

```text
mkfs/
  include/img/        img_io、状态码、插件 ABI 公开头
  src/cmd/            参数解析、确认、流程编排
  src/loader/         格式名检查、动态加载、ABI 校验
  src/partition/      GPT/MBR 布局、分区表、分区视图
  src/fs/             FAT16/FAT32/exFAT/NTFS
  formats/raw/        产出 yumedisk-img.raw.dll/.so
  formats/vdi/        产出 yumedisk-img.vdi.dll/.so
  formats/common/     第一方插件私有：标准 C 文件接口不足处的薄封装
  tests/              加载器、SDK、插件与迁移回归测试
```

- `yumedisk-mkfs` 仅链接 `cmd`、`loader`、`partition`、`fs` 和 C 运行库；不链接
  `raw`、`vdi` 目标。
- 实际产品和第一方插件目标使用 C11 编译；仅为第三方 C/C++ ABI 兼容测试启用一个
  C++ 测试插件目标，不把 C++ 设为项目主实现语言。
- 平台相关代码只保留两类：加载器中的 DLL/SO 加载差异，以及 `formats/common/`
  中标准 C 文件接口不足的动作。插件源码不按 Windows、Linux 各写一份。
- Linux 插件目标设置 `PREFIX ""` 且输出名恰为 `yumedisk-img.<format>.so`；Windows
  输出名恰为 `yumedisk-img.<format>.dll`。
- 第三方只需要 `mkfs/include/img/` 的公开头和一个 C11 或 C++ 编译器；不在 SDK
  头文件中包含 `mkfs/src`、`formats` 或 `stdio_file.h` 等内部路径。公开头带
  `extern "C"` 保护，保证 C 和 C++ 看到同一 ABI。

### 4.6 测试用第三方插件

- `mkfs/tests` 构建一个独立插件目标 `yumedisk-img.mock.dll/.so`，只包含公开 SDK 头，
  不链接 `mkfs` 内部静态库；`open` 返回一个基于临时文件的测试用 `img_io`，并记录
  `resize`、`flush`、`close` 调用。插件描述声明 `.mock` 扩展名，用于验证 `AUTO`。
  该测试插件用 C 和 C++ 各构建一份，其中 C++ 版本只用于验证两种实现使用同一
  C ABI 并都能被加载。
- 再构建一个故意返回旧 `abi_version` 或缺失入口的测试模块，用来验证加载器拒绝。
- 另构建一个声明 `.mock` 或 `.conflict` 相同扩展名的测试插件，验证 `AUTO` 在
  扩展名冲突时拒绝，且不调用任何插件的 `open`。
- 测试加载前不登记任何格式名；`--format mock` 和 `--format auto` 配合 `.mock`
  路径能加载成功，即证明加载路径没有白名单。

## 5. 测试工作

| 项 | 验收 |
| --- | --- |
| 构建产物 | Windows 构建产出 `yumedisk-mkfs.exe`、`yumedisk-img.raw.dll`、`yumedisk-img.vdi.dll`；Linux 构建产出对应可执行文件和 `.so`，名称无 `lib` 前缀变化；两端使用同一份插件源码 |
| 跨平台文件操作 | Windows 和 Linux 构建出的 RAW/VDI 插件都能加载并完成打开、读写、`resize`、`flush`、关闭；插件源码除公共头外不出现 `CreateFileW`、`SetEndOfFile`、`FlushFileBuffers`、`fsync` 等平台分支，平台动作只出现在 `formats/common` |
| 可执行文件独立性 | 删除全部格式插件后，`--help` 可用；执行 `--format raw` 返回“插件文件不存在”，不崩溃、不回退 RAW |
| 第三方插件 | 不修改 `mkfs`，把测试 `yumedisk-img.mock.dll/.so` 放到可执行文件目录后，`--format mock` 加载成功并完成读写、刷盘、关闭 |
| C/C++ ABI 兼容 | 用 C 和 C++ 分别实现的测试插件使用同一份公开头、同一入口和同一描述结构，均能被加载并完成读写；C++ 插件内部抛出的异常在导出边界转换为错误码，不穿过 C ABI |
| `AUTO` 扩展名匹配 | 未传 `--format` 或传 `--format auto` 时，`disk.vdi` 选中 VDI、`disk.img` 选中 RAW、`disk.mock` 选中测试插件；扩展名大小写不影响匹配；不逐个调用未匹配插件的 `open` |
| `AUTO` 匹配失败 | 无扩展名、未知扩展名返回扩展名无匹配；两个插件声明同一扩展名返回冲突；任一候选插件加载或 ABI 校验失败时 `AUTO` 返回该错误；显式 `--format mock` 仍只加载目标插件 |
| 命名与路径边界 | `--format ../evil`、含 `/`、`\`、`.`、空串、超长名均返回参数错误；不存在格式返回插件不存在；不访问当前工作目录和系统库路径；`AUTO` 忽略目录中不符合命名约定的文件 |
| 加载失败分类 | 非法动态库、缺少入口、旧 ABI、结构大小不匹配分别返回对应错误，且不调用插件 `open` |
| `img_io` 范围 | `read_at` / `write_at` / `fill_range` 在 `[0, size)` 边界和越界返回正确结果；越界写不扩容 |
| 逻辑 `resize` | 扩容后旧数据不变、新区读零、`size_bytes` 更新；缩容后尾部丢弃；不满足块对齐或父盘约束时失败且容量和数据不变；重新打开后容量与数据一致 |
| `flush` 与关闭 | 写入后 `flush` 成功，重新打开能读回；`close` 释放全部插件句柄；插件模块在最后一个句柄关闭后才卸载 |
| RAW 回归 | 新建、打开已有、格式化 FAT16/FAT32/exFAT/NTFS，GPT/MBR 读写和挂载行为与迁移前一致 |
| VDI 回归 | 新建动态盘、固定盘、打开已有盘、journal 恢复、safe repair、UUID、discard、compact 的现有测试全部迁移并继续通过 |
| 多文件与父盘边界 | 测试插件用两个分段和一个只读父盘提供连续逻辑盘：写入不改父盘；缺少分段或父盘时 `open` 失败且无泄漏句柄 |
| 源树清理 | 仓库不存在 `imgfmt/` 源码和构建目标；源码和构建脚本无 `img_file_open`、`IMG_FORMAT_VDI`、`imgfmt-tests` 等旧入口 |
| 文档链接 | `docs/` 内指向已删除 `imgfmt` 文档的链接全部更新或删除；归档索引和旧归档 `README.md` 均标明作废 |

Windows 和 Linux 各用同一份插件源码构建并运行测试；交叉编译可验证产物能生成，
但动态加载和文件行为至少要在目标平台各跑一遍。Linux 侧要验证 `.so` 动态加载、
`dlopen` 失败分类和 `yumedisk-img.<format>.so` 文件名。实现完成后在 `docs/progress/`
记录实际构建命令、测试结果和未完成原因，不把完成项留在本待办中。

## 6. 开发原则

本轮遵循 [`docs/development/development-principles.md`](../development/development-principles.md)，
逐条约束如下：

1. **极简核心**：只做 `RAW` 和 `VDI` 的迁移与当前所需插件 ABI；不新增插件注册表、
   通用 key-value 格式参数、探测协议、VMDK/VHD 等未实现格式，也不为未来格式保留
   空壳接口。`AUTO` 只读取插件描述中声明的扩展名并精确匹配，不在加载器写格式名或
   扩展名表，不通过逐个调用 `open` 或读取文件内容探测格式。文件操作先使用 C 标准库
   现有接口，只为标准库缺少的动作写最小封装，不另造通用文件抽象或平台适配层。
2. **激进更新**：同一轮修改 `mkfs`、测试和构建，直接删除 `imgfmt/` 和 `img_file`
   路径，不保留新旧接口并存期、兼容桥或 `imgfmt` 静态库转发层。
3. **单一来源**：格式文件命名、ABI 校验和动态加载只在 `mkfs/src/loader/` 实现；
   `img_io` 语义、函数声明和插件入口只在 `mkfs/include/img/` 定义一份，C 与 C++
   实现都包含同一份头；第一方插件共有的标准库缺口动作（64 位定位、截断、持久化
   屏障、Windows 宽路径打开）只在 `mkfs/formats/common/` 写一份，标准库能直接完成
   的调用不再复制或包装。
4. **边界检查**：格式名、路径、动态库入口、ABI 版本和结构大小在加载器入口一次
   校验；`img_io` 访问区间在公开调用入口校验；插件 `open` 校验路径、父盘和分段
   是否存在。下层不再重复判断上层已经校验过的参数。
5. **结构重构与层次依赖**：依赖方向固定为 `mkfs` 编排层 → `img_io` / SDK →
   格式插件 → C 标准库文件接口及 `formats/common` 薄封装；`partition` 和 `fs` 不依赖
   插件内部头文件、平台文件 API 或标准库文件实现；`formats/common` 只被第一方
   插件使用，不进入公开 SDK。
6. **删除优先**：删除 `imgfmt/` 目录、`img_file_open`、格式枚举分发、`img_file`
   对象和两份宿主 `img_io` 实现；VDI 专项公开函数不再从 `mkfs` 导出，只保留插件
   内部实现和测试。按用户明确要求，`docs/tmp/archive/2026-06-19-imgfmt-resource-model/`
   的草案原文不删除，只在归档说明中标记作废。
7. **测试覆盖**：除现有 RAW/VDI 行为回归，重点覆盖动态加载失败、非法格式名路径
   穿越、ABI 不匹配、第三方插件、`img_io` 越界、逻辑 `resize` 的成功与失败、
   `flush` 后重开、多文件/父盘打开失败和句柄释放；删除依赖旧 `img_file` 和
   `io_stdio` 的失效测试，不把历史测试继续挂在旧接口上。
8. **文档跟随实现**：代码切换时同步删除或改写 `docs/projects/imgfmt/`、公开 SDK
   文档、`mkfs` 文档、根 README 和总览索引；归档草案只保留“作废 + 替代待办”的
   状态说明，不继续写成当前设计。
9. **语言风格**：文档、错误文本和注释写清执行者、动作对象和可观察结果；错误消息
   写具体插件名、路径或状态码，不写“加载失败”而不说明失败位置。避免使用项目文档
   词表禁止的抽象说法和重复段落。

轮次级约束：

- 不把 `imgfmt` 里的 VDI 专项公开 API 原样搬进新 SDK；只有 `mkfs` 实际使用的通用
  `img_io` 和插件 ABI 进入公开面。
- 不把插件内部 `RAW`/`VDI` 结构体、块表或 VDI 头定义放入 `mkfs/include/img/`。
- 不为 Windows、Linux 各写一套格式插件文件实现；平台差异只允许出现在加载器和
  `formats/common` 的标准库缺口封装中。
- 本轮 `mkfs` 和第一方 `RAW` / `VDI` 插件实际使用 C11 编写，不借“允许 C++”把现有
  格式或上层代码改写成 C++；C++ 只用于第三方插件兼容性测试，且必须使用同一
  C ABI 和公开 SDK 头。
- 不新增除逻辑容量调整外的磁盘管理产品语义；`resize` 的底层文件实现留在格式插件。
- 第三方插件验证必须在 `mkfs` 源码树之外只使用公开头编译并通过命名约定加载，不能用
  内部测试入口或修改加载器名单替代。
