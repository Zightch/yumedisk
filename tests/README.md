# Regression Tests

这批回归脚本用于验证 urgent control 抢占发送在真实 `whole` 与 `gateway + storer` 链路下是否仍会被高并发 `read/write` 饥饿。

目录：

- `tests/whole/run.ps1`: 起 `storer(role=whole)` 和一个 `client-stress`。
- `tests/gateway-storer/run.ps1`: 起 `gateway + storer(role=storer)` 和一个 `client-stress`。
- `tests/common/client-stress`: 真实客户端压力工具，不挂盘，只做 `auth/open/describe/read/write/close`。
- `tests/common/scripts/run-all.ps1`: 顺序跑两组场景。
- `tests/common/scripts/merge-trace.ps1`: 合并多进程 trace。
- `tests/common/scripts/assert-trace.ps1`: 对 merged trace 做基础断言。
- `tests/common/trace/schema.md`: trace 字段说明。
- `tests/out`: 每次运行的日志、trace、临时配置与二进制产物。

快速开始：

```powershell
pwsh -File .\tests\whole\run.ps1
pwsh -File .\tests\gateway-storer\run.ps1
pwsh -File .\tests\common\scripts\run-all.ps1
```

每次运行结束后，场景目录下都会生成：

- `logs/*.log`
- `trace/*.ndjson`
- `merged.ndjson`
