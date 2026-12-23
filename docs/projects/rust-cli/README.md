# rust-cli

`windows/rust-cli` 是最小命令行宿主，主要用于协议验证、联调和快速挂载测试。

## 索引

- [目录组织](#目录组织)
- [命名规范](#命名规范)
- [实现原则](#实现原则)
- [协议启动](#协议启动)
- [诊断记录](#诊断记录)
- [test 命令](#test-命令)
- [网络实现](./network.md)

## 范围

- `windows/rust-cli` 是 `BackendRust` 的最小宿主 CLI，通过 stdio 提供启动、网络盘挂载、建盘、查询、删盘和退出控制
- 承接 `docs/protocols/network/` 之外的 rust-cli host 侧策略
- 不重复定义 wire protocol、共享数据面 body 或状态码
- stdio 命令、BackendRust devid、`host-media` 的 `NetworkMedia`/`RawFileMedia` 绑定和 cleanup 收在这里
- `denseMem`、文件盘和网络盘复用各自模块；连接复用、认证/开盘/描述、generation、binding 和重连由共享 `network-core::NetworkRuntime` 统一处理
- `CliHost` 不复制 connection/session 状态机，也不直接编排重连协议

## 目录组织

- `src/lib.rs`：crate 入口与 `NetworkMedia`（`host_media::NetworkMedia<CliMediaDiagnostics>` 的类型别名）re-export；`NetworkCacheDefaults` 由 `host_media` 直接提供，不在本 crate 重导出。
- `src/main.rs`：CLI 入口、命令分发、生命周期控制。
- `src/network/mod.rs`：`host_media::NetworkMedia` 的 rust-cli 诊断适配与类型别名；不持有 media 实现。
- `src/cli/host/`：宿主层
  - `mod.rs`：`CliHost` 定义、session 开关、查询与配置入口。
  - `session.rs`：`SessionSlot`，持有当前 BackendRust `Session` 并在关闭/重开时替换。
  - `types.rs`：宿主层请求、选择器与结果 DTO。
  - `disk.rs`：本地盘创建、网络盘挂载、删盘与 devid 清理。
  - `capture.rs`：`debug capture` 的 `.ydcap` 写入和网络盘 `TracingMedia` 装饰器。
  - `poll.rs`：从会话取事件（`next_event`），以及把网络盘 data-changed 通知转给驱动。
  - `mount.rs`：`NetworkMountRegistry`、网络会话与连接清理、`data-changed` devid 标记。
  - `media.rs`：容量换算与 `host_media::RawFileMedia` 打开。
  - `tests.rs`：`#[cfg(test)]` 测试，由 `cli/host/mod.rs` 以 `mod tests;` 引入。
- `src/cli/test/`：`test` 常驻测试子命令、参数解析与弹出测试。
- `src/cli/shell/`：交互 shell
  - `mod.rs`：交互循环与命令执行。
  - `parse.rs`：命令解析与参数校验。
  - `output.rs`：帮助、状态与调试输出。
  - `reap.rs`：从会话取事件，处理网络盘 data-changed，以及死网络盘清理。
  - `tests.rs`：`#[cfg(test)]` 测试，由 `cli/shell/mod.rs` 以 `mod tests;` 引入。
- `src/diagnostics/`：YDDR 诊断 provider、快照注册与上报。
- `src/startup/`：启动参数、单实例与协议激活。
- `src/bin/network-auth-open.rs`：网络认证辅助入口。

## 命名规范

Rust 命名规范见 [BackendRust 命名规范](../backendrust/README.md#命名规范)。

## 实现原则

- 先确保最小流程可运行，不加交互式花样抽象。
- CLI 输出优先面向调试与验收，保持直接。
- 优先复用 `BackendRust` 的公开面，不直接侵入其私有实现。
- 网络盘通过 `network_core::NetworkRuntime` 的统一 endpoint/session 入口连接；CLI 不直接调用 auth/open/describe 编排重连。
- 网络盘和 raw file 介质都使用 `host_media` crate：`NetworkMedia` 负责 cache、adopt 和诊断，本 crate 只提供 `MediaDiagnostics` 实现与装配。
- 系统弹出事件由 `backend_rust` 内置 `on_event` 在 `StopRequest` 做可逆准备；有暂存时的写回或回滚由本盘提交线程完成，没有暂存时在回调内直接完成状态迁移。CLI 只通过会话的 `next_event` 取事件并记录，不删盘、不回 ack。
- devid 与 `NetworkMedia` 绑定逻辑会话 `DiskSession`，不绑定某一代物理连接；断线期间保持 devid，只有终态或主动删除才清理。
- CLI 不枚举系统可见盘路径，不等待系统盘路径出现，不承担系统盘读写压测入口。

## 协议启动

当前 `rust-cli` 已接入 `yumedisk://` 协议启动链，固定用于最小 browser import 验证。

当前支持的协议形态固定为：

```text
yumedisk://import-network-disk?entry=<urlencoded entry url>
```

其中：

- `entry` 必须是 `http://` 或 `https://` URL
- `entry` 当前由外部面板或本地模拟器提供
- `rust-cli` 收到协议后只拉取 `entry` 并打印结果，不自动执行 `auth`、`consume` 或挂载

当前 `entry` 响应字段固定为：

- `display_name`
- `server_url`
- `claim_code`
- `consume_url`

固定约定：

- 前 3 项用于后续人工执行 `auth`
- `consume_url` 当前只做标准输出打印
- `rust-cli` 不缓存这 4 个字段，也不把它们写入本地配置

当前启动路径固定为：

1. 进程启动后先解析启动参数
2. 只接受“无参数”或“单个 `yumedisk://...` 参数”两种形态
3. 使用 Windows 命名 mutex 判断是否已有主实例
4. 若已有主实例：
   - 无参数直接退出
   - 带协议参数时，通过命名管道把整个 URI 投递给主实例后退出
5. 若没有主实例：
   - 当前进程成为主实例
   - 先启动后台协议监听
   - 若本次启动带协议参数，先本进程自己处理该 URI
   - 再进入现有交互 shell

这意味着：

- 热启动依赖“第二进程投递 URI 后退出”
- 冷启动依赖“首进程先处理协议，再进入 shell”
- 当前重复进程检查只允许使用 Windows 命名 mutex，不允许扫描任务名或进程名

当前 `entry` 成功返回后，`rust-cli` 固定打印：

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

`rust-cli` 通过 YDDR 提供联调诊断入口，交互 shell 固定支持：

```text
diag start
diag status
diag stop
```

CLI 侧固定差异：

- 日志根目录固定为当前用户家目录下的 `.yumedisk/log`，每次 start 创建独立的时间 session 目录；
- `rust-cli.exe` 只检查自身目录下精确命名的 `yddr-winapi.dll`，不搜索环境变量、工作目录或系统 DLL 路径；`build.rs` 会在 Windows 构建时用 CMake 构建 native observer 并复制到 exe 同目录；
- `DiagnosticManagerConfig` 使用 60 秒生命周期超时，与 tauri-client 对齐；
- DLL 不存在时 WinAPI provider 状态为 `unavailable`，但 Rust recorder session 仍正常启动、停止并生成 complete manifest；
- `diag status` 输出 session、provider、recorder、incident coordinator、sidecar 和原生 observer 状态，并单独输出 `diag_process` 行；
- 停止和日志结束期间不持有 `CliHost` 业务互斥锁；
- 进程退出顺序固定为先停止 YDDR、采集仍存活的 Backend/network/cache final snapshot，再执行 `CliHost::shutdown()`；
- 当前旁置 DLL只用于 `rust-cli` 开发联调。

provider 顺序、incident、snapshot、process sampler、覆盖率与容量规则见 [YDDR 运行时](../yddr/runtime.md) 与 [容量与聚合](../yddr/capacity.md)；session 一致性和解析工具见 [YDDR README](../yddr/README.md)。

## test 命令

`test` 是 rust-cli 的常驻开发者测试命令，不按 debug/release 或环境变量隐藏。它直接
共享宿主的 `Arc<SessionSlot>`（当前会话持有者），测试线程不拿 `CliHost` 业务锁。

```text
test <subcommand> [key=value ...]
test stop
test status
test list
```

当前本地/驱动子命令（均接受 `[stall_ms=5000]`、`[abort_on_stall=false]` 控制进度看门狗）：

- `test concurrency-add-remove [threads=8] [rounds=0] [delay_ms=0] [size=<mib>] [disposition=adopt|discard]`
- `test create-race [threads=8] [devid=1] [rounds=0] [size=<mib>]`
- `test remove-race [threads=8] [rounds=0] [size=<mib>]`
- `test normal-200 [rounds=200] [size=<mib>]`
- `test devid-reuse-200 [rounds=200] [devid=1] [size=<mib>]`
- `test session-close-200 [rounds=200] [size=<mib>]`
- `test close-remove-race [rounds=200] [threads=2] [size=<mib>]`
- `test system-eject-200 [rounds=200] [size=<mib>]`（需要管理员权限）
- `test hold [disks=4] [size=<mib>] [name_prefix=ydtest]`

`pause-renegotiate` / `network-reconnect` 需要 server 环境，当前返回“暂不支持”。

`test status` 输出计数、耗时、最后错误、进度年龄、stalled、lifecycle 分布、managed
disks、事件队列深度、worst disk wait、hold 的 devid/friendly name，以及 YDDR 的
`diag_budget`/`diag_budget_probe` 摘要。`test stop` 置停止标志后等待 5 秒；超时报告
`threads_still_running=N` 并保留线程，不强制退出。

测试期间 `mem`/`file`/`auth`/`rm` 被拒绝；`test stop/status/list` 始终可用。外部 I/O
由管理员脚本直接读写 `\.\PhysicalDriveN`，rust-cli 不实现裸设备 I/O。

互斥规则：

- `session-close-200`、`close-remove-race` 必须为空 backend、无网络挂载；已有普通盘时
  直接拒绝，因为测试会关闭整个会话并清掉所有盘。
- `create-race`、`devid-reuse-200` 要求指定 devid 当前空闲，避免和普通盘共用 devid。
- 其他测试可以和普通盘并存，但测试运行期间普通建删盘命令仍被拒绝。
