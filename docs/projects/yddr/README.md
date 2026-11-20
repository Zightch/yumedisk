# YDDR

YDDR（YumeDisk Diagnostic Recorder）的框架分层、session、事件字段、容量和运行规则。故障分析顺序与开销验收见 [`docs/validation/YDDR诊断日志分析.md`](../../validation/YDDR诊断日志分析.md)；普通用户操作与隐私范围见 [tauri-client 诊断日志](../tauri-client/diagnostics.md)。

## 索引

- [运行时与 provider](./runtime.md)
- [容量与聚合](./capacity.md)

## 1. 分层与线程划分

YDDR 固定分为三层：

```text
宿主控制与产品语义
  -> DiagnosticSessionManager / ProductRecorder / incident / snapshot
  -> 固定容量 incident + critical + normal recorder
  -> 唯一 collector / SessionStore

同进程 yddr-winapi.dll
  -> IAT / 动态解析观测
  -> 固定容量 native ring
  -> 独立 native writer
  -> Rust recorder callback

ProcessObserver
  -> 独立低频 sampler
  -> 资源、模块与 recorder 自观测
```

业务线程上的 Rust 入口只做 generation 校验、固定字段编码和非阻塞入队；原生 hook 只做 TLS/原子状态、必要的 pending correlation、可选栈采集和 native ring 入队。日志文件 I/O、字典去重和 summary 生成不在业务线程执行。ring、host recorder 或 session 容量不足时累计 dropped 状态，不把诊断失败返回成业务 I/O 失败。

## 2. Session 一致性

分析前先检查：

1. `manifest.json` 能解析，session ID、generation、schema 和所有事件文件一致。
2. `manifest.state` 为 `complete`，并存在内容有效的 `complete.marker`。
3. `summary.txt` 与 manifest 最终统计一致。
4. `events-*.bin` 和 `dictionary.bin` 没有 checksum 错误或截断尾。
5. provider 最终状态为 stopped，`normal_dropped_full`、`critical_dropped_full`、`incident_dropped_full`、`dropped_capacity`、`incident_dropped_capacity`、`dropped_collector_failed` 和字典容量状态均已读取。

缺少 `complete.marker`、manifest 仍为 `recording` 或尾部截断不代表目录无价值。读取器会保留已经写出的 chunk；分析结论必须标注 session incomplete，并避免把缺失的最终事件解释成“程序没有执行”。

## 3. 事件与关联

所有事件共用 session generation、单调时间、进程/线程 ID 和统一 envelope。主要 provider 为：

- Product：event、span、counter、state transition、incident 和 snapshot；
- WinAPI：network、file/device、wait/sync、thread/process、module/exception、memory/time 和 error；
- Process：资源样本、模块 load/unload 和 sampler 错误。

跨层分析以单调 ticks 为排序依据。operation/request/product-session、correlation、incident、stack 和 snapshot ID 用于关联；UTC 只用于人工对齐，不能拿会回拨的 wall clock 计算延迟。

pending/completion 必须成对理解：pending 表示提交已被系统接受但尚未终结，不是致命错误；completion 通过 overlapped/correlation ID 回到提交事件。997、996、10035 等值必须同时检查 API、flags、raw error、last error、WSA error 和后续 completion，不能脱离调用语义只按数字判定掉线。

`DeviceIoControl/NtDeviceIoControlFile` 的 `control_code=0x222402` 表示 YumeDisk 应用命令。带 `DEVICE_COMMAND` flag 时，`device_command` 保存 48 字节固定输入头偏移 4 的原始命令号：heartbeat=`6`、WriteAckBatch=`23`、CancelSlot=`25`、PostEventSlot=`27`、SubmitEventSlot=`28`、AttachControl=`30`、DetachControl=`31`、ReadBatch=`32`、WriteBatch=`33`、AdoptStagingAck=`34`；未知命令保留原始数字。没有该 flag 表示输入不是目标 IOCTL、长度不足或指针不可安全读取，不能把 `device_command=0` 擅自解释为命令 0。submission 与已关联的 wait/IOCP completion 必须携带相同命令号。

旧单槽命令号 `20`（PostReadSlot）、`21`（PostWriteSlot）、`22`（ReadAck）和 `24`（SubmitSlot）已从协议删除，历史 session 中出现这些数字时只按旧版本现场处理，不对应当前命令。

## 4. 内部解析工具

从仓库根目录执行：

```powershell
cargo run --manifest-path windows/yddr/Cargo.toml --example session-inspect -- <session-directory>
cargo run --manifest-path windows/yddr/Cargo.toml --example session-inspect -- <session-directory> --coverage-details
cargo run --manifest-path windows/yddr/Cargo.toml --example session-inspect -- <session-directory> --winapi-details
```

第一条输出摘要；只有 coverage 存在 unknown/failed 或需要审计排除项时才使用第二条。需要定位日志洪水、聚合缺口、某一 API 的 stored/represented 比例或按 YumeDisk 命令区分设备调用时使用第三条；其 `winapi_volume` 同时输出 `command_present` 与 `device_command`，避免正常分析被逐 API 数据淹没。

工具会只读输出：

- session complete、generation、事件/字典数和截断状态；
- process resource 最小/最大值、模块 load/unload 和 sampler 错误；
- incident、snapshot、summary 和 unavailable/failed/budget 状态；
- WinAPI 实际记录数、aggregate 数、聚合代表的调用总量、样本数和各结果类别；
- 模块 identity、raw stack 到 module/RVA 的映射率及符号化问题；
- import/dynamic WinAPI coverage 的 hooked/excluded/unknown/failed 分类。

解析工具不修改 session。若需要其他统计，应在 `windows/yddr/examples/session-inspect.rs` 或 store API 上增加只读解码，不使用脚本猜测二进制布局。

## 5. 用户机回传检查

收到用户目录后至少保留：

- 整个 session 文件夹；
- `tauri-client.exe` SHA-256、文件大小和版本来源；
- 复现的大致本地时间、是否看到 Windows 盘消失、Tauri 显示状态以及用户点击关闭日志是否成功；
- 若没有掉盘，也要保留一次正常关闭的 session，用于确认 coverage、栈、资源、关联和停止完成是否到位。

日志不包含业务 payload 和认证材料，但仍按内部诊断材料保存。对外共享前遵守 [tauri-client 诊断日志](../tauri-client/diagnostics.md) 的隐私范围。
