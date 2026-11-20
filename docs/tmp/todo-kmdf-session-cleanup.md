# KMDF 会话清理与看门狗收尾

状态：待修。STOP 握手 VM 联调时发现，与 `todo-stop-adopt.md` 不是同一条线。

## 现象

强杀挂载中的 `rust-cli` 后：

- 进程从常规枚举里消失，`taskkill` 报“没有正在运行的实例”，但
  `Get-CimInstance Win32_Process` 仍能看到它，线程与句柄都在；
- `Local\YumeDisk.RustCli.Singleton` 互斥量被占住，新的 `rust-cli` 启动后直接
  `InstanceAction::Exit`，退出码 0、无输出；
- `rust-cli.exe` 文件句柄不释放，覆盖下载失败；
- `pnputil /restart-device ROOT\SCSIADAPTER\0000` 返回“需要重启才能完成配置操作”，
  只有重启 VM 能清掉。

## 原因

1. 应用每盘常驻一个 `POST_EVENT_SLOT`，miniport 把它记在
   `Disk->EventSlot.PendingSrb`，只有交付 `StopPending`、`TargetRemoved` 或移除
   target 时才完成。
2. 进程终止关闭控制设备句柄，触发 `ControlEvtFileCleanup` →
   `ControlSessionCleanup`（`windows/YumeDiskKMDF/YumeDiskKMDF/session/session.c:360`）。
3. `ControlSessionCleanup` 先 `WdfTimerStop(..., TRUE)` 停掉看门狗
   （`session.c:372`），再做 `ControlSendSessionCleanup`、
   `ControlSessionDrainInFlightIo`、`ControlSessionDrainPendingSlots`。
4. `ControlSessionDrainCounter`（`session.c:155`）用
   `KeWaitForSingleObject(..., NULL)` 无超时等计数归零。只要一个 event slot 或
   in-flight 请求没被 miniport 完成，cleanup 就永远不返回，file close 不结束，
   进程卡在终止态并保留所有内核句柄。
5. 看门狗（`CTRL_SESSION_WATCHDOG_TIMEOUT_MS = 10000`）只处理“句柄还开着但心跳停了”；
   句柄关闭时它先被停掉，而且它自己的收尾也调用同一套无界 drain。

## 修法

先做最小的一条，验证后再决定是否补兜底：

1. **miniport 在 session close 时完成挂起的事件槽**：`RemoveAllDisks` 带
   `YUMEDISK_SESSION_CLOSE_FLAG` 到达后，对该 session 的每个 target 完成
   `EventSlot.PendingSrb`，并清掉 latch。event slot 的所有者是 miniport，完成也应该
   由它负责。
2. **有界 drain**：`ControlSessionDrainCounter` 加超时（建议 10 s，和看门狗一致）。
   超时后记录诊断并按失败完成剩余请求，不再无限等待。只在第 1 条仍无法覆盖时补。
3. 不给每个 WDFREQUEST 注册取消回调：改动面大，且第 1 条能覆盖常驻 slot；
   读写批次的取消已有 `CANCEL_SLOT` 路径。

## 验证

- 挂载 1 个盘、保持 event slot 挂起，强杀 `rust-cli`：进程在数秒内完全退出，
  单实例互斥量和 exe 句柄释放，新进程能立即启动。
- 有未完成写时强杀：同样能退出；驱动把该 target 的在途写按失败完成。
- 强杀后不需要重启设备或 VM。
- 回归：正常 `exit` 仍然走同一清理路径，不出现重复完成或 bugcheck。

## 文档

- 修完后在 `docs/protocols/driver-app/io-lifecycle.md` 的会话销毁或热插拔一节
  补充“持锁进程被强杀时的完成语义”。
- progress 记录复现步骤、修复点与强杀验证结果。
