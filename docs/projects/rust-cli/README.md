# rust-cli

`windows/rust-cli` 是最小命令行宿主，主要用于协议验证、联调和快速挂载测试。

## 索引

- [二进制入口](#二进制入口)
- [目录组织](#目录组织)
- [命名规范](#命名规范)
- [实现原则](#实现原则)
- [generic 命令面](#generic-命令面)
- [协议启动](#协议启动)
- [诊断记录](#诊断记录)
- [rust-cli_tests 命令](#rust-cli_tests-命令)
- [网络实现](./network.md)

## 范围

- `windows/rust-cli` 是 `BackendRust` 的最小宿主 CLI，通过 stdio 提供启动、网络盘挂载、建盘、状态查看、删盘、抓包、诊断和退出控制
- 承接 `docs/protocols/network/` 之外的 rust-cli host 侧策略
- 不重复定义 wire protocol、共享数据面 body 或状态码
- stdio 命令、BackendRust devid、`host-media` 的 `NetworkMedia`/`RawFileMedia` 绑定和 cleanup 收在这里
- `denseMem`、文件盘和网络盘复用各自模块；连接复用、认证/开盘/描述、generation、binding 和重连由共享 `network-core::NetworkRuntime` 统一处理
- 宿主层不复制 connection/session 状态机，也不直接编排重连协议

## 二进制入口

`Cargo.toml` 关闭 `autobins`，三个二进制由 `src/bin/` 下的入口分别调用 `src/lib.rs` 的 `run_generic`、`run_tests`、`run_net_only`：

- `rust-cli_generic.exe`：常规 CLI。启动时获取协议单实例和共享驱动命名锁，随后立即打开 BackendRust/AppKernel 会话；支持 `yumedisk://` 协议入口，进入交互 shell 后执行 [generic 命令面](#generic-命令面) 中的命令。
- `rust-cli_tests.exe`：开发者压力测试入口。启动只获取共享驱动命名锁，不打开 BackendRust 会话；顶层命令直接是测试子命令和 `stop`/`status`/`list`/`help`/`exit`/`quit`，测试命令开始时才按需打开干净会话，说明见 [rust-cli_tests 命令](#rust-cli_tests-命令)。
- `rust-cli_net-only.exe`：网络认证和开盘探测入口。参数固定为 `<server_url> <claim_code>`，命令为 `state`/`auth`/`open`/`close`/`help`/`exit`/`quit`；不获取驱动锁、不打开 BackendRust 会话，也不依赖 generic 的启动和诊断逻辑。

`rust-cli_generic` 与 `rust-cli_tests` 互斥：两者共用同一把驱动命名锁，后启动的一方报 `driver-lock-busy:` 并退出。`rust-cli_net-only` 不参与这把锁。

## 目录组织

- `src/lib.rs`：crate 入口、`run_generic`/`run_tests`/`run_net_only` 导出与 `NetworkMedia`（`host_media::NetworkMedia<CliMediaDiagnostics>` 的类型别名）re-export；`CacheConfig` 由 `host_media` 直接提供，不在本 crate 重导出。
- `src/bin/`：`rust-cli_generic.rs`、`rust-cli_tests.rs`、`rust-cli_net-only.rs`，只负责调用 `lib.rs` 的入口函数。
- `src/driver_lock.rs`：`rust-cli_generic` 与 `rust-cli_tests` 共用的驱动命名锁 `Local\YumeDisk.RustCli.Driver`。
- `src/generic.rs`：常规 CLI 模块入口，委托 `generic::startup` 启动。
  - `src/generic/startup.rs`：单实例准备、驱动命名锁、主实例启动顺序和协议 URI 处理。
    - `startup/args.rs`：启动参数解析，只接受无参数或单个 `yumedisk://` 参数。
    - `startup/protocol.rs`：只接受网络盘导入动作，要求 entry 响应包含 `consume_url`，不自动消费。
  - `src/generic/shell.rs`：交互循环与命令分发。
    - `shell/parse.rs`：命令与参数解析、校验。
    - `shell/output.rs`：帮助、`stats`、磁盘列表、抓包和 cache 配置输出。
    - `shell/reap.rs`：后台 reaper，负责排空 BackendRust 事件、转发网络 data-changed 和清理待删网络盘。
    - `shell/tests.rs`：`#[cfg(test)]` 测试，由 `generic/shell.rs` 以 `mod tests;` 引入。
- `src/tests/`：`rust-cli_tests` 入口与测试引擎。
  - `mod.rs`：顶层命令循环、按需会话生命周期、诊断注册与退出顺序。
  - `engine/model.rs`：测试种类、默认配置、计数器与运行状态。
  - `engine/parse.rs`：测试命令与参数解析。
  - `engine/manager.rs`：测试线程启动、停止与 watchdog。
  - `engine/runners.rs`：各测试实现；`engine/eject.rs`：系统弹出测试；`engine/report.rs`：`status`、`list` 和 help 输出。
- `src/net_only/mod.rs`：`rust-cli_net-only` 的探测连接和交互命令。
- `windows/host-runtime/src/`：两个宿主共用的 `SessionSlot`、建盘失败介质归还、Compact 协商、URI 解析、entry 获取与单实例通信。应用各自指定互斥量和管道名称。管道监听退出时取消未完成的连接和读请求，等系统结束该次 I/O 后释放缓冲区。
- `src/backend.rs`：`CliHost` 定义与会话开关、统计、cache 默认值、诊断注册、`img_host` 格式注册表、shutdown 和单盘压缩入口。
  - `backend/types.rs`：宿主层请求、选择器与结果 DTO。
  - `backend/disk.rs`：本地盘创建、网络盘挂载、删盘与 devid 清理；文件盘按扩展名通过 `img_host::ImgHost::open_existing` 打开 RAW 或插件格式。
  - `backend/capture.rs`：管理采集会话并写入 `.ydcap`；`backend/capture/media.rs` 的 `TracingMedia` 记录网络盘交给介质的读写请求。
  - `backend/poll.rs`：从会话取事件（`next_event`）和把网络盘 data-changed 通知转给驱动。
  - `backend/mount.rs`：`NetworkMountRegistry`、网络会话与连接清理、`data-changed` devid 标记。
  - `backend/media.rs`：容量换算和内存盘介质构造。
  - `backend/command_line.rs`：命令行分词。
  - `backend/tests.rs`：`#[cfg(test)]` 测试，由 `backend.rs` 以 `mod tests;` 引入。
- `src/network/mod.rs`：`host_media::NetworkMedia` 的 rust-cli 诊断适配与类型别名；不持有 media 实现。
- 文件格式注册表来自共享应用层 crate `windows/img-host`（`img_host`）：`ImgHost` 负责扫描可执行文件同目录、校验插件 ABI 2、记录坏插件、扩展名匹配、打开/创建适配和 `OtherFmtFileMedia` 包装；`rust-cli` 只调用其公开接口，不复制插件规则。不带 `repair=true` 打开已有插件镜像时不传 `SAFE_REPAIR`，插件返回的 `ImageState`（`Unknown` / `Clean` / `Repairable` / `Unrepairable`）保留在 `ImgHostError` 并随错误文本输出；`file ... repair=true` 通过 `ImgHost::open_existing(..., repair=true)` 传入 `SAFE_REPAIR`，可直接修复并挂载。
- `src/diagnostics/`：YDDR 诊断 provider、快照注册与上报（`mod.rs`、`provider.rs`、`report.rs`）。

## 命名规范

Rust 命名规范见 [BackendRust 命名规范](../backendrust/README.md#命名规范)。

## 实现原则

- 先确保最小流程可运行，不加交互式花样抽象。
- CLI 输出优先面向调试与验收，保持直接。
- 优先复用 `BackendRust` 的公开面，不直接侵入其私有实现。
- 网络盘通过 `network_core::NetworkRuntime` 的统一 endpoint/session 入口连接；CLI 不直接调用 auth/open/describe 编排重连。
- 网络盘和 raw file 介质都使用 `host_media` crate：`NetworkMedia` 负责 cache、adopt 和诊断，`RawFileMedia` 负责 RAW 文件盘，本 crate 只提供 `MediaDiagnostics` 实现与装配。文件格式插件通过共享应用层 crate `img_host` 接入：`CliHost` 启动时从可执行文件同目录加载注册表，坏插件只记录在 `load_errors()`，不阻塞启动；`file` 按扩展名匹配 RAW 或插件，插件介质包装为 `OtherFmtFileMedia` 并走槽路径，不使用页交付。
- `img_host` 的构建脚本用 CMake 构建 `mkfs` 的 `raw`/`vdi`/`vmdk`/`qcow2` 第一方插件，把 `yumedisk-img.raw.dll`、`yumedisk-img.vdi.dll`、`yumedisk-img.vmdk.dll`、`yumedisk-img.qcow2.dll` 复制到 cargo 当前 profile 目录，与 `rust-cli_generic.exe` 同目录。
- 系统弹出事件由 `backend_rust` 内置 `on_event` 在 `StopRequest` 做可逆准备；有暂存时的写回或回滚由本盘提交线程完成，没有暂存时在回调内直接完成状态迁移。CLI 通过会话的 `next_event` 记录 `StopRequest`/`StopResult`/`DeviceRemoved`，不在事件回调里删盘或回 ack；终态失效的网络盘由后台 reaper 按规则清理并关闭逻辑会话。
- 一个逻辑会话只对应一个本地 devid，`LogicalSessionId` 取 devid 的数值。
- devid 与 `NetworkMedia` 绑定逻辑会话 `DiskSession`，不绑定某一代物理连接；断线期间保持 devid，只有终态或主动删除才清理。
- 网络挂载 metadata 从 `DiskSession::metadata()` 和 `DiskSession::remote_disk_id()` 实时读取，不保存副本。
- 后台 reaper 是唯一维护调度者：排空 BackendRust 事件、转发网络 data-changed、清理待删网络盘都在 reaper 线程执行，前台命令循环不重复执行这些动作。
- `cc` 只影响后续新建的网络挂载，参数规范化复用 `host-media`/`cache` 的 `CacheConfig::normalized()`。
- 压缩按网络盘单独开关：`auth` 挂载时压缩默认关闭，`compact devid=<id> <true|false>` 只作用于指定的已挂载网络盘。
- CLI 不枚举系统可见盘路径，不等待系统盘路径出现，不承担系统盘读写压测入口。

## generic 命令面

`rust-cli_generic` 交互 shell 的顶层命令固定为：

- `help`：打印命令表
- `stats`：输出完整信息，包括 session 状态、BackendRust 聚合统计、所有托管磁盘和所有网络挂载
- `devls`：只列出托管 devid
- `fmtls`：列出内置 `raw` 和已加载插件格式，以及插件加载错误
- `mem size=<mib> [sparse=<true|false>] [ro=<true|false>] [page=<true|false>] [depth=<n>] [workers=<n>] [devid=<id>]`
- `file <path> [ro=<true|false>] [repair=<true|false>] [depth=<n>] [workers=<n>] [devid=<id>]`：按扩展名匹配 `.img`/`.raw`/无后缀到内置 RAW，其他后缀匹配已加载插件；未知后缀、插件缺失或加载失败、插件打开失败、非法镜像和文件不存在分别报错；文件盘始终不使用页交付。`repair=true` 时以 `SAFE_REPAIR` 打开可安全修复的镜像并直接完成修复后挂载；不带 `repair` 或 `repair=false` 时保持原样直接打印插件错误，不做交互询问；`repair=true` 与 `ro=true` 同时使用时镜像可修复但仍因只读被拒绝
- `auth <server_url> <claim_code> [devid=<id>|<id>] [cache=<true|false>] [rocache=<true|false>] [reconnect=<true|false>]`
- `cc [fifo=<blocks>] [lru=<blocks>] [flushio=<n>] [block=<bytes>] [scan=<ms>] [ttl=<ms>] [flushlimit=<bytes>] [flushbatch=<bytes>] [readahead=<bytes>] [bigread=<bytes>] [bigwrite=<bytes>]`
- `compact devid=<id> <true|false>`：单盘运行时压缩开关，必须明确指定单个 devid，不接受 `devid=all`
- `rm devid=<id>|devid=all`：删除一个盘或全部盘
- `capture start [path=<file>]` / `capture stop` / `capture status`：顶层 `.ydcap` 采集命令，`TracingMedia` 与文件格式见 [网络实现](./network.md#runtime-命令面与缓存开关)
- `diag start` / `diag status` / `diag stop`：YDDR 诊断
- `exit` / `quit`：关闭会话并退出

固定约定：

- `stats` 一次输出 session 状态、BackendRust 聚合统计、逐盘托管信息和逐条 `network_mount` 挂载信息；`devls` 只输出托管 devid 列表
- `fmtls` 输出 `file_format_count=<n>` 和逐条 `fmt=<name> source=<builtin|plugin> extensions=<list> [plugin=<file>]`，并追加 `fmt_load_error file=<file> format=<name|-> error=<detail>`；不存在旧 `ls` 命令或别名
- `compact` 只接受单个已挂载网络盘的 devid，`devid=all` 直接拒绝；不存在全局压缩开关
- `rm devid=all` 先固定待处理列表，再逐盘尝试；某块失败不阻断后续盘，逐盘输出 `rm ...` 后输出 `rm_summary total=... succeeded=... failed=...`；有失败时整体命令返回失败
- `auth` 可选参数省略时 `cache` 默认 `true`、`rocache` 默认 `false`、`reconnect` 默认 `false`

## 协议启动

当前 `rust-cli_generic` 已接入 `yumedisk://` 协议启动链，固定用于最小 browser import 验证。

当前支持的协议形态固定为：

```text
yumedisk://import-network-disk?entry=<urlencoded entry url>
```

其中：

- `entry` 必须是 `http://` 或 `https://` URL
- `entry` 当前由外部面板或本地模拟器提供
- `rust-cli_generic` 收到协议后只拉取 `entry` 并打印结果，不自动执行 `auth`、`consume` 或挂载

当前 `entry` 响应字段固定为：

- `display_name`
- `server_url`
- `claim_code`
- `consume_url`

固定约定：

- 前 3 项用于后续人工执行 `auth`
- `consume_url` 当前只做标准输出打印
- `rust-cli_generic` 不缓存这 4 个字段，也不把它们写入本地配置

当前启动路径固定为：

1. 进程启动后先解析启动参数
2. 只接受“无参数”或“单个 `yumedisk://...` 参数”两种形态
3. 使用 Windows 命名 mutex 判断是否已有主实例
4. 若已有主实例：
   - 无参数直接退出
   - 带协议参数时，通过命名管道把整个 URI 投递给主实例后退出
5. 若没有主实例：
   - 当前进程成为主实例
   - 获取共享驱动命名锁；被 `rust-cli_tests` 占用时报 `driver-lock-busy:` 退出，不按协议转发处理
   - 启动后台协议监听
   - 安装 YDDR 诊断
   - 打开 BackendRust/AppKernel 会话；打开失败直接报错退出，不进入 shell，也不处理协议 URI
   - 若本次启动带协议参数，先本进程自己处理该 URI
   - 进入交互 shell

这意味着：

- 热启动依赖“第二进程投递 URI 后退出”
- 冷启动依赖“首进程先处理协议，再进入 shell”
- 当前重复进程检查只允许使用 Windows 命名 mutex，不允许扫描任务名或进程名

当前 `entry` 成功返回后，`rust-cli_generic` 固定打印：

```text
protocol_entry_ok display_name="..." server_url="..." claim_code="..." consume_url="..."
```

失败时固定打印：

```text
protocol_entry_error reason="..." status=... entry="..."
```

当前这条协议链只用于导入材料预览和联调验证；实际网络认证仍由用户后续手工执行：

```text
auth <server_url> <claim_code>
```

固定不做：

- 不自动调用 `consume_url`
- 不自动创建网络盘卡片
- 不自动进入挂载或确认对话框

## 诊断记录

`rust-cli_generic` 与 `rust-cli_tests` 都安装同一套 YDDR 诊断，并在 `diagnostics::install()` 之后注册 AppKernel budget probe 和 backend snapshot provider；`rust-cli_tests` 的网络挂载诊断快照使用默认空快照。`rust-cli_net-only` 不安装诊断，也不依赖 generic 的诊断逻辑。

generic 交互 shell 固定支持：

```text
diag start
diag status
diag stop
```

tests 没有 `diag` 命令，诊断摘要随 `status` 的 `test_diag ...` 行输出。

CLI 侧固定差异：

- 日志根目录固定为当前用户家目录下的 `.yumedisk/log`，每次 start 创建独立的时间 session 目录；
- `rust-cli_generic.exe` 与 `rust-cli_tests.exe` 只检查自身目录下精确命名的 `yddr-winapi.dll`，不搜索环境变量、工作目录或系统 DLL 路径；`build.rs` 会在 Windows 构建时用 CMake 构建 native observer 并复制到 exe 同目录；
- `DiagnosticManagerConfig` 使用 60 秒生命周期超时，与 tauri-client 对齐；
- DLL 不存在时 WinAPI provider 状态为 `unavailable`，但 Rust recorder session 仍正常启动、停止并生成 complete manifest；
- `diag status` 输出 session、provider、recorder、incident coordinator、sidecar 和原生 observer 状态，并单独输出 `diag_process` 行；
- generic 不对整个 `CliHost` 加锁；诊断停止和日志收尾不占用磁盘变更锁；
- generic 退出顺序固定为：交互循环结束 → 停止后台 reaper → 停止 YDDR 并采集仍存活的 Backend/network/cache final snapshot → `CliHost::shutdown()`；
- `rust-cli_tests` 退出顺序固定为：stop 测试线程 → 关闭会话 → 关闭诊断；诊断注册在 `diagnostics::shutdown()` 之后释放；
- 当前旁置 DLL 只用于 `rust-cli` 开发联调。

provider 顺序、incident、snapshot、process sampler、覆盖率与容量规则见 [YDDR 运行时](../yddr/runtime.md) 与 [容量与聚合](../yddr/capacity.md)；session 一致性和解析工具见 [YDDR README](../yddr/README.md)。

## rust-cli_tests 命令

`rust-cli_tests` 是独立的常驻开发者测试二进制，不按 debug/release 或环境变量隐藏。启动只获取共享驱动命名锁和安装诊断，不打开 BackendRust 会话；顶层命令直接是测试子命令。

```text
<subcommand> [key=value ...]
stop
status
list
help
exit | quit
```

当前测试子命令（均接受 `[stall_ms=5000]`、`[abort_on_stall=false]` 控制进度看门狗）：

- `concurrency-add-remove [threads=8] [rounds=0] [delay_ms=0] [size=<mib>] [disposition=adopt|discard]`
- `create-race [threads=8] [devid=1] [rounds=0] [size=<mib>]`
- `remove-race [threads=8] [rounds=0] [size=<mib>]`
- `normal-200 [rounds=200] [size=<mib>]`
- `devid-reuse-200 [rounds=200] [devid=1] [size=<mib>]`
- `session-close-200 [rounds=200] [size=<mib>]`
- `close-remove-race [rounds=200] [threads=2] [size=<mib>]`（`threads` 只能是 2）
- `system-eject-200 [rounds=200] [size=<mib>]`（需要管理员权限）
- `hold [disks=4] [size=<mib>] [name_prefix=ydtest]`

默认 `size` 为 1 MiB，`stall_ms` 为 5000，`abort_on_stall` 为 false。`list` 和 `help` 输出同一份命令清单。

会话生命周期：

- 启动时没有打开 BackendRust 会话；`stop`/`status`/`list`/`help`/`exit`/`quit` 不打开会话
- 测试命令开始时，如果已有测试线程运行则拒绝并提示 `test already running`，需要先执行 `stop`
- 没有运行中的测试时，测试命令先同步关闭旧会话，再打开一份干净的 BackendRust 会话并启动测试线程
- 测试自然结束或 `stop` 都保留会话，供 `status` 读取 backend snapshot；下一次测试命令开始前同步关闭旧会话
- 进程退出时关闭会话；退出顺序见 [诊断记录](#诊断记录)

`status` 输出上次或当前测试的计数、耗时、最后错误、进度年龄、stalled 与 stall_reported、lifecycle 分布、托管磁盘、事件队列、worst disk wait、hold 的 devid/friendly name，以及 YDDR 诊断摘要（含 `diag_budget` 与 `diag_budget_probe`）。还没有测试 run 时输出 `test_status state=idle reason=no-test-has-run`。`stop` 置停止标志后等待 5 秒；超时报告 `test_stop state=timed_out threads_still_running=N` 并保留线程，不强制退出。

测试约束：

- `session-close-200`、`close-remove-race` 要求当前会话没有托管盘；已有盘时直接拒绝，因为测试会关闭整个会话
- `create-race`、`devid-reuse-200` 要求指定 devid 当前空闲
- `hold` 创建的盘保持到测试停止，供外部管理员脚本直接读写 `\\.\PhysicalDriveN`；rust-cli 不实现裸设备 I/O
