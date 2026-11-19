# rust-cli

`windows/rust-cli` 是最小命令行宿主，主要用于协议验证、联调和快速挂载测试。

## 索引

- [协议启动](#协议启动)
- [诊断记录](#诊断记录)
- [网络实现](./network.md)

## 范围

- 承接 `docs/protocols/network/` 之外的 rust-cli host 侧策略
- 不重复定义 wire protocol、共享数据面 body 或状态码
- stdio 命令、BackendRust target、`host-media` 的 `NetworkMedia`/`RawFileMedia` 绑定和 cleanup 收在这里
- 连接复用、认证/开盘/描述、generation、binding 和重连由共享 `network-core::NetworkRuntime` 统一处理
- `CliHost` 不复制 connection/session 状态机，也不直接编排重连协议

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

固定行为：

- 日志根目录固定为当前用户家目录下的 `.yumedisk/log`，每次 start 创建独立的时间 session 目录；
- `rust-cli.exe` 只检查自身目录下精确命名的 `yddr-winapi.dll`，不搜索环境变量、工作目录或系统 DLL 路径；
- DLL 存在且 ABI 匹配时按需加载 WinAPI provider，同一进程后续 session 复用已初始化 observer；
- DLL 不存在时 WinAPI provider 状态为 `unavailable`，但 Rust recorder session 仍正常启动、停止并生成 complete manifest；
- DLL 存在但损坏、缺少导出或 ABI 不兼容时，`diag start` 直接失败，不按“缺失 DLL”降级；
- 每次 session 的 provider 顺序固定为 `incident -> process -> winapi`；停止时反向先关闭 WinAPI hook，再由 process provider 写入最终资源样本，最后由 incident provider 写事故结束、session final snapshot 和 summary；
- YDDR 只维护一个进程级 incident coordinator。产品错误、超过 2 秒的非预期慢调用、WinAPI 调用失败、transport/session 失效、cache 失败和掉盘决策都会进入同一条 5 秒事故窗口；窗口内后续触发复用主 incident ID，不再由各组件分别分配互不关联的事故号；
- incident 的开始快照、窗口结束快照和 session final 快照由独立的 `yumedisk-diagnostic-incident` worker 异步采集。每个 provider 回调预算为 10ms，只允许有界 `try_lock` 和数字转换；拿不到状态时写 `unavailable`，回调失败、超预算和落盘拒绝都有独立标志与计数；
- 当前 `rust-cli` 注册 BackendRust、网络挂载表、`network-core` session/connection/transport 和 cache 快照。现场覆盖 AppKernel 会话与响应队列、挂载/cleanup 状态、pending 请求及最老等待、heartbeat timer、heartbeat/urgent/normal 发送队列、当前不可中断 frame、TLS/decoder/read-write progress、cache job 队列、最老 job、dirty/temp/pre-write 和 heavy-I/O 在途量；这些快照只保存中立数字，不保存服务器地址、disk ID、路径、payload、领盘码或 secret；
- transport 断开会在 connection 状态销毁前先提交一份 inline 快照；网络 I/O、remote session close、AppKernel broken、cache failure 和 terminal drop 决策也会写产品触发。若 WinAPI 已经开启事故窗口，这些触发会直接加入同一个 incident；
- 每个事故结束时写 `IncidentSummary`，汇总触发数、产品/WinAPI/process 事件数、snapshot requested/captured/unavailable/failed/dropped 和结束原因；事故 start/final snapshot 与 summary 使用独立 incident reserve，session-final snapshot、coverage 和 complete 的写入使用 finalization reserve，即使普通事件容量已满也不互相挪用；
- process provider 只使用一个名为 `yumedisk-diagnostic-process-sampler` 的低频线程：默认每 2 秒采集进程资源、每 5 秒核对模块，只有达到变化阈值、30 秒 heartbeat、初始样本或最终样本时才写事件；
- 资源样本包含 working set、private/commit、虚拟地址 reserve/commit/private/mapped/image、page fault、handle/thread/heap、进程 I/O counters，以及 recorder 队列深度、batch、落盘字节、分片数、容量状态和丢弃量；allocation 指标由业务按需调用协作式采样接口累计，首版不 hook 或全量记录每次分配；
- 首版线程观测方式固定为 `EVENT_STACKS_ONLY`：不使用 `SuspendThread`、PSS 或默认 ETW sampled profile，不为周期采样暂停业务、loader 或 heap 线程；产品运行时会为非零结果、incident、abandoned span、超过 250ms 的 span 和显式 `instant_with_stack` 捕获当前事件线程栈；
- process provider 记录模块 load/unload、base/size、路径 SHA-256、build ID 和 PDB GUID/age；日志只公开 image/PDB basename，不写模块完整路径。session 级 stack/string/module dictionary 共用同一 ID 空间，冲突会令 session 失败；
- 离线 `StackReport` 会合并 process 周期模块事件与 WinAPI 即时 module load/unload，按时间区间处理 unload 和 base reuse，并把 raw address 解析为 module/base/RVA；可注入符号解析器，缺少符号时仍保留 raw/module/RVA。开发期可执行 `cargo run --example session-inspect -- <session-dir>` 检查资源、模块、栈映射和 coverage；
- `diag status` 输出 session、provider、recorder、incident coordinator、sidecar 和原生 observer 状态，包括事故主 ID、触发合并数、snapshot 结果、summary、队列丢弃、ring、pending、在途 hook、WinAPI coverage 分类和错误字段；
- `diag status` 的 `diag_process` 行单独输出 sampler 生命周期、采集/写入/未变化计数、资源和模块失败、load/unload 与当前活动模块数；
- provider 停止时会把当前产品模块的 WinAPI import、动态符号解析及 hooked/excluded/unknown/failed 分类写入 session；这些最终覆盖元数据使用独立保留区，即使普通事件已达到 session 容量上限也不能令正常 stop 失败；
- 997 pending、996 incomplete、10035 WouldBlock 和仅处于 incident 上下文的事件不占用 critical 队列；预期会阻塞的 wait/sleep/select/IOCP wait 即使耗时较长也只保留时序和栈，不自动开启慢调用事故；事故起点和终态失败仍使用 critical 保留通道；
- 重复 start/stop 为幂等操作；进程退出时若诊断仍在运行，会在生命周期超时内执行 stop、排空并完成 session。
- process sampler 使用条件变量接收停止通知，不依赖采样周期自然到期；start 等待首个样本 ready，stop 受统一 deadline 约束且不执行无界 `join`。若 worker 未在期限内退出，仍保留其所有权，后续 `diag stop` 可继续重试，不能启动下一代 session 覆盖现场。

诊断生命周期不持有 `CliHost` 业务互斥锁。停止和日志结束期间，磁盘事件、网络响应、session notice 和掉盘回收链不会因为 shell 命令分发锁而被暂停。进程退出时必须先停止 YDDR、采集仍存活的 Backend/network/cache final snapshot，再执行 `CliHost::shutdown()`；反向顺序会让最终现场退化为对象已销毁后的 unavailable。

当前旁置 DLL只用于 `rust-cli` 开发联调。正式 `tauri-client` 不从安装目录接受用户可替换的同名 DLL，后续统一使用版本化资源释放和校验流程。
