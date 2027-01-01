# server 文件镜像格式插件支持

## 目标

- server 支持 `mkfs` 第一方格式插件 `yumedisk-img.vdi`、`yumedisk-img.vmdk`、`yumedisk-img.qcow2`（以及任意第三方格式插件）。
- `raw` 是 server 内置能力，可直接使用 mmap 或回退普通读写；server 不加载 `yumedisk-img.raw.dll/.so`。
- 自动格式只由配置省略、空值或 `AUTO`（大小写不敏感）触发；`auto` 为保留格式名，mkfs、img-host、server 均跳过 `yumedisk-img.auto` / `yumedisk-img.AUTO` 插件。
- 文件盘不存在时不自动创建目录或文件；缺失直接报错退出，不留下空文件。
- 插件路径只走 `read_at` / `write_at` / `flush` / `close` 读写回退；raw 保持现有 mmap 尝试与失败回退。

## 配置

- `StorerConfig` 新增 `StorageFileFormat`；省略/空值/`AUTO`（大小写不敏感）= 自动。
- 仅文件盘模式解析该字段；`ram_size` 模式忽略。
- 显式格式值为 `[a-z0-9][a-z0-9_-]*`（macOS/Linux/Windows 同规则），显式指定时忽略文件扩展名。
- 模板写入 `storage_file_format = "AUTO"`；更新配置测试和文档。

## 插件加载与 ABI

- 新增 `server/internal/imgplugin`，使用纯 Go `github.com/ebitengine/purego` 动态加载（保持 `CGO_ENABLED=0`）。
- 仅加载可执行文件同目录 `yumedisk-img.<format>.dll/.so`；不搜索 CWD/PATH。
- 校验 `img_plugin_desc`（当前 ABI 2、结构大小）、入口符号、扩展名声明、`img_instance` 布局；跳过 `raw`/`auto` 插件；坏插件记录并跳过；扩展名冲突按文件名排序保留先者（与 img-host 一致）。
- 自动匹配：`.img`/`.raw`/无后缀 -> 内置 raw；其他扩展名 -> 插件声明扩展名；不探测文件内容。
- 显式格式：`raw` -> 内置 raw；其他 -> 仅加载该格式插件（不扫描其他插件）。
- 插件平台：仅启用 `linux/amd64`、`linux/arm64`、`windows/amd64`（及后续 64 位平台）；`linux/arm`/`arm_hf` 使用 stub，非 raw 文件盘启动明确报不支持，raw/内存盘仍可用。
- 插件后端：`OPEN_EXISTING`（禁止创建）、大小取 `img_instance.io.size_bytes`；插件提供端负责并发安全；通过 `byteio` 公共绑定直接交付嵌入 ByteIO，ByteIO 状态映射到 `storage` 错误；后端先 `flush` 后调用管理 `close` 并释放模块，不映射宿主文件。
- 接入 `backend.Prepare` 与 `storage.Store`（统一 ioGate/range/context 检查），不改 `Core/Export/SessionService` 对外状态模型；启动日志记录实际 format、path、access、source 与 mmap 配置/实际值。

## 存储行为

- 后端准备只打开已有文件（不调用 `MkdirAll` 或 `O_CREATE`）；写模式 `O_RDWR`，只读选项使用 `O_RDONLY`。
- raw mmap 保持现有逻辑（默认开启、平台支持且成功才生效，否则回退 os.File）。
- 插件不 mmap，始终插件回调读写。
- 文件不存在、父目录缺失、格式不支持、插件加载失败均在启动阶段失败退出，不产生任何文件或目录。
- 已存在空文件仍由 `Core` 返回 `ErrEmptyStorageBackend`。

## 测试与文档

- config：默认 AUTO、省略/显式/大小写、模板、保存加载、RAM 忽略。
- storage：缺失文件/目录不创建，空文件行为，raw mmap 回退。
- imgplugin：filename/format/extension 规则、raw/auto 跳过、坏插件、冲突、mock/真实插件打开与读写、错误映射、平台 stub。
- storer/gateway：整盘 VDI/VMDK/QCOW2 文件通过 whole 与 gateway+storer 读写、重启、RO、缺失文件失败。
- mkfs/img-host：增加 `auto` 保留插件名跳过测试；保持其他行为不变。
- 打包：amd64/arm64 可选把插件复制到 storer 同目录，arm/arm_hf 仅 raw；更新 server README、`docs/projects/server/network.md`、`docs/projects/server/README.md`。
- 主代理后续在 VM Debian / 本机实机验收，并可选部署 VM11。
