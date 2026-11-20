# YDDR 诊断日志分析

本文只保留 YDDR session 的故障分析顺序和开销验收方法。框架分层、session 一致性、事件字段、容量与聚合见 [YDDR 项目文档](../projects/yddr/README.md)；普通用户只需按 [tauri-client 诊断日志](../projects/tauri-client/diagnostics.md) 开始、复现、关闭并发送整个目录。

## 1. 故障分析顺序

统一按以下顺序分析，避免先从单条错误跳到结论：

1. **一致性**：确认 complete/incomplete、truncated、capacity 和 dropped；先界定证据缺口。检查项见 [YDDR session 一致性](../projects/yddr/README.md#2-session-一致性)。
2. **覆盖率**：检查当前产品模块的 WinAPI coverage；存在 unknown/failed 时先确认目标调用是否根本未被观测。
3. **事故窗口**：按 incident ID 找触发、开始/结束 snapshot 和 `IncidentSummary`，确认多层错误是否属于同一事故。
4. **系统调用链**：按 thread、operation/correlation 和 QPC 还原提交、pending、readiness/wait、completion、错误返回和 close。
5. **应用决策链**：关联产品 span、session/transport 状态、AppKernel broken、cache failure 和 terminal drop decision，区分“系统返回错误”与“应用把错误判成致命”。
6. **资源与调度**：对齐 process sample、queue depth、最老 pending、线程/handle、working set/private/commit 和 recorder 自身积压，检查饥饿、长尾或日志反压。
7. **调用栈**：先使用 raw module/RVA；有匹配 PDB 时再离线符号化。缺少符号不能抹掉 raw address，也不能把第三方模块地址误认成产品函数。

针对 997，必须找到错误从具体 Windows API 返回的事件、同一 operation 的后续 completion/重试、Rust/应用层收到的映射结果，以及最终 session/transport/drop 决策。只有“日志里出现 997”不足以证明 997 本身导致 TCP 关闭。

## 2. 开销验收方法

固定 probe 同时执行 loopback TCP echo、文件写入/同步/读取和 payload 一致性校验，并输出 wall time、吞吐、网络/文件 p50/p95/p99/max、进程 CPU、working set/private bytes、事件量和所有 dropped counter。

```powershell
cargo build --manifest-path windows/yddr/Cargo.toml --example overhead-probe --release
.\windows\yddr\target\release\examples\overhead-probe.exe disabled <yddr-winapi.dll> 16384
.\windows\yddr\target\release\examples\overhead-probe.exe enabled  <yddr-winapi.dll> 16384
```

两种模式都加载同一 DLL并安装同一 manager；disabled 不执行 start，enabled 才启动 provider 和 session。每次运行使用独立进程，至少交替重复 5 轮并比较中位数和范围，不能拿单次冷启动结果作结论。disabled 必须满足 `recorder_present=false`、`session_present=false`、`events=0`、所有 dropped 为 0；enabled 必须生成一个带 `complete.marker` 的 session、payload 结果不变且所有队列错误可见。

该 probe 是 4 KiB 高频系统调用微基准，用于放大 observer 固定成本，不等同于 64 KiB 网络帧、12 Mbps 公网或实际文件资源管理器负载。发布验收还必须在 `vm_win11` 和目标用户机执行 start/stop、挂盘和读写场景。
