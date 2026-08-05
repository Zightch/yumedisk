# rust-cli

`windows/rust-cli` 是最小命令行宿主，主要用于协议验证、联调和快速挂载测试。

## 索引

- [协议启动](#协议启动)
- [诊断记录](#诊断记录)
- [网络实现](./network.md)

## 边界

- 承接 `docs/protocols/network/` 之外的 rust-cli host 侧策略
- 不重复定义 wire protocol、共享数据面 body 或状态码
- 连接复用、挂载注册、cleanup 和命令入口都收在这里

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

固定口径：

- 前 3 项用于后续人工执行 `auth`
- `consume_url` 当前只做标准输出打印
- `rust-cli` 不缓存这 4 个字段，也不把它们写入本地配置

当前启动路径固定为：

1. 进程启动后先解析启动参数
2. 只接受“无参数”或“单个 `yumedisk://...` 参数”两种形态
3. 使用 Windows 命名 mutex 判断是否已有主实例
4. 若已有主实例：
   - 无参数直接退出
   - 带协议参数时，通过命名管道把完整 URI 投递给主实例后退出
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

当前这条协议链只用于导入材料预览和联调验证；真实网络认证仍由用户后续手工执行：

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

固定行为：

- 日志根目录固定为当前用户家目录下的 `.yumedisk/log`，每次 start 创建独立的时间 session 目录；
- `rust-cli.exe` 只检查自身目录下精确命名的 `yddr-winapi.dll`，不搜索环境变量、工作目录或系统 DLL 路径；
- DLL 存在且 ABI 正确时按需加载 WinAPI provider，同一进程后续 session 复用已初始化 observer；
- DLL 不存在时 WinAPI provider 状态为 `unavailable`，但 Rust recorder session 仍正常启动、停止并生成 complete manifest；
- DLL 存在但损坏、缺少导出或 ABI 不兼容时，`diag start` 明确失败，不按“缺失 DLL”降级；
- 每次 session 固定先启动 YDDR `process` provider，再启动 `winapi` provider；停止时反向先关闭 WinAPI hook，再由 process provider 写入最终资源样本，避免最终样本遗漏 recorder 与原生 observer 的收束状态；
- process provider 只使用一个名为 `yumedisk-diagnostic-process-sampler` 的低频线程：默认每 2 秒采集进程资源、每 5 秒核对模块，只有达到变化阈值、30 秒 heartbeat、初始样本或最终样本时才写事件；
- 资源样本包含 working set、private/commit、虚拟地址 reserve/commit/private/mapped/image、page fault、handle/thread/heap、进程 I/O counters，以及 recorder 队列深度、batch、落盘字节、分片数、容量状态和丢弃量；allocation 指标由业务按需调用协作式采样接口累计，首版不 hook 或全量记录每次分配；
- 首版线程观测口径固定为 `EVENT_STACKS_ONLY`：不使用 `SuspendThread`、PSS 或默认 ETW sampled profile，不为周期采样暂停业务、loader 或 heap 线程；产品运行时会为非零结果、incident、abandoned span、超过 250ms 的 span 和显式 `instant_with_stack` 捕获当前事件线程栈；
- process provider 记录模块 load/unload、base/size、路径 SHA-256、build ID 和 PDB GUID/age；日志只公开 image/PDB basename，不写模块完整路径。session 级 stack/string/module dictionary 共用同一 ID 空间，冲突会令 session 明确失败；
- 离线 `StackReport` 会合并 process 周期模块事件与 WinAPI 即时 module load/unload，按时间区间处理 unload 和 base reuse，并把 raw address 解析为 module/base/RVA；可注入符号解析器，缺少符号时仍保留 raw/module/RVA。开发期可执行 `cargo run --example session-inspect -- <session-dir>` 检查资源、模块、栈映射和 coverage；
- `diag status` 输出 session、provider、recorder、sidecar 和原生 observer 状态，包括队列丢弃、ring、pending、在途 hook、WinAPI coverage 分类和错误字段；
- `diag status` 的 `diag_process` 行单独输出 sampler 生命周期、采集/写入/未变化计数、资源和模块失败、load/unload 与当前活动模块数；
- provider 停止时会把当前产品模块的 WinAPI import、动态符号解析及 hooked/excluded/unknown/failed 分类写入 session；这些最终覆盖元数据使用独立保留区，即使普通事件已达到 session 容量上限也不能令正常 stop 失败；
- 997 pending、996 incomplete、10035 WouldBlock 和仅处于 incident 上下文的事件不占用 critical 队列；事故起点和真实终态失败仍使用 critical 保留通道；
- 重复 start/stop 为幂等操作；进程退出时若诊断仍在运行，会在生命周期超时内执行 stop、排空并完成 session。
- process sampler 使用条件变量接收停止通知，不依赖采样周期自然到期；start 等待首个样本 ready，stop 受统一 deadline 约束且不执行无界 `join`。若 worker 未在期限内退出，仍保留其所有权，后续 `diag stop` 可继续重试收束，不能启动下一代 session 覆盖现场。

诊断生命周期不持有 `CliHost` 业务互斥锁。停止和日志收束期间，磁盘事件、网络响应、session notice 和掉盘回收链不会因为 shell 命令分发锁而被暂停。

当前旁置 DLL只用于 `rust-cli` 开发联调。正式 `tauri-client` 不从安装目录接受用户可替换的同名 DLL，后续统一使用版本化资源释放和校验流程。
