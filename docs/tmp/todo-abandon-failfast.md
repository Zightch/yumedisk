# 关闭路径 fail-fast 后续验证 TODO

状态：实现已落地并归档，本文只保留尚未执行完的验证项。abandon 已删除，debug
fail-fast 和 release 无限等待已提交（`83c9ab0a`、`ab447cdc`）；契约见
`docs/protocols/driver-app/close-invariants.md`，验证结果见
`docs/progress/2026-12-03/2026-12-03.md`。

## 目标要求

- 补齐 release 硬挂确认：在可丢弃/可快照的 VM 上确认清理卡死时表现为打不开、
  退不掉、重启卡住、只能断电，验证 release 没有超时兜底和泄漏分支。
- 把正常路径压测从当前 21 轮提升到至少 200 轮（debug + Verifier），确认零误报、
  无池和句柄增长。
- 如果要求 cleanup 超时也能确定性注入，补一个 SCSI 侧延迟钩子；当前
  `TestCloseTimeoutMs` 只在 cleanup 真处于 pending 时命中。
- 对 `RemoveAllDisks` 的实例快照修复做并发 CreateDisk / RemoveAllDisks 压测，
  确认旧 sweep 不会重置复用后的新实例。
- 任何验证项发现真实缺陷时，按 `close-invariants.md` 的不变式编号定位并修代码，
  不放宽 release 语义。

## 当前现状

- `83c9ab0a` 删除 close-abandon 路径，debug 阶段检查 + `CTRL_CLOSE_FAULT` 快照 +
  `0xE2, 'YDCF'` bugcheck；release 使用 `CTRL_WAIT_INFINITE_MS`，无自触发崩溃。
- `RemoveAllDisks` 在 deactivate 前快照 target 实例，按实例结算和 sweep；SCSI
  debug 残留检查用 `0xE2, 'YDCS', target, residualMask`。
- `ab447cdc` 增加 debug 注入 `TestCloseTimeoutMs`、`TestDropSlotRelease`。
- 已跑：release 8 轮 64 MiB 正常循环 0 失败；debug 9 轮 0 失败；Verifier
  （Special Pool/Pool Tracking/Force IRQL/Deadlock/WDF）4 轮 0 失败；
  `TestDropSlotRelease=1` 命中 `0xE2 (0x59444346, 1, 2, snapshot)`。
- 未跑：release 硬挂确认；200 轮 Verifier 压测；cleanup 延迟确定性注入；
  并发 CreateDisk/RemoveAllDisks 压测。
- 测试机现象：debug bugcheck 重启后控制接口可能报 `0xC0000225`，重新
  `devtidy install` 后恢复；已写入 `projects/driver/testing.md`。

## 工作内容

1. 在可丢弃/可快照的 VM 上做一次 release 硬挂确认，记录现象、断电恢复步骤和
   没有触发自触发 bugcheck 的证据。
2. 在 debug + Verifier 下跑至少 200 轮挂载/卸载循环，记录误报、池和句柄计数；
   若 200 轮不可行，先跑 50 轮并记录实际覆盖。
3. 评估是否需要 SCSI 侧 `TestCleanupDelayMs` 钩子；需要则实现并在 debug 下命中
   `reason=Timeout, stage=CleanupSend`。
4. 用两个客户端或一个客户端快速 `rm` + 重新挂载，压并发 CreateDisk /
   RemoveAllDisks，确认实例快照和 SCSI sweep 检查下无丢请求。
5. 完成上述项后，把结果追加到 `docs/progress/2026-12-03/2026-12-03.md`，更新
   契约文档的测试映射，并按工作流清空本文。

## 实现细节

- **release 硬挂**：使用可丢弃 VM 或 VMware 快照；测试前记录恢复方式。可以尝试在
  会话打开时禁用 SCSI 设备或让 miniport 不响应；如果无法安全制造，保留"未执行"
  并写明原因，不用 debug 钩子冒充 release 行为。
- **200 轮**：脚本循环 `r3_verify.py`，每轮记录 `ok`、耗时、是否有 bugcheck；
  每 20 轮检查一次池和句柄计数。Verifier 打开时单轮会变慢，分批跑，避免单次
  MCP 调用超时。
- **SCSI 延迟钩子**：在 `DiskHandleRemoveAllDisks` 入口按驱动加载时读到的
  `TestCleanupDelayMs` 做 `KeStallExecutionProcessor`；只在 debug 构建编译，
  release 忽略。延迟值要覆盖 5 秒检测窗口，但只在测试 VM 使用。
- **并发生命周期**：用两个 `rust-cli` 进程或快速 `rm target` + `auth target`
  触发 target 复用；观察 `DiskFreeQueuedStateForInstances` 的实例检查是否跳过
  旧 sweep，且新请求不丢。

## 测试工作

| 项 | 验收 |
| --- | --- |
| release 硬挂 | 控制设备打不开、App 退不掉、重启卡住；断电恢复；无自触发 bugcheck |
| 200 轮 normal（debug + Verifier） | 0 误报、0 bugcheck、池/句柄无增长 |
| cleanup 延迟注入 | debug 命中 `reason=Timeout, stage=CleanupSend`，dump 参数正确 |
| 并发 CreateDisk/RemoveAllDisks | 新实例请求不丢、无残留检查命中、无 bugcheck |
| 回归 | 完成后重跑 cache/direct 冒烟和 doc 链接检查 |

## 开发原则

1. 极简核心：只补验证项，不新增 release 分支、策略开关或第二套超时行为；SCSI
   延迟钩子只在 debug 编译，release 不读取。
2. 激进更新：验证发现缺陷时直接改对应路径，不保留旧行为和新行为并存。
3. 单一来源：验证结果只写 progress，契约只写 `close-invariants.md`，不在 TODO
   复制正文。
4. 边界检查：测试钩子的输入在入口校验；不变量检查仍只在关闭边界。
5. 结构重构与层次依赖：如果为测试在 SCSI 增加钩子，放进现有 control/queue
   组件，不新建跨层中转；不把测试逻辑混进正常 sweep。
6. 删除优先：验证完成后删除临时钩子配置和测试脚本产物；不把只用于测试的开关
   留在 release 文档里。
7. 测试覆盖：按上表覆盖 release 硬挂、200 轮、cleanup 延迟和并发生命周期；
   不只重复正常路径。
8. 文档跟随实现：验证结果、未执行原因和测试机恢复步骤同步到 progress、
   `testing.md` 和契约文档的测试映射。
9. 语言风格：记录具体现象、命令、参数和结果；不写"验证通过"而没有轮次和条件。

轮次级约束：本轮只做验证和必要的测试钩子，不改数据面、不改 App 协议、不恢复
abandon；release 语义（无超时、无自触发崩溃、硬挂）不在验证中改变。
