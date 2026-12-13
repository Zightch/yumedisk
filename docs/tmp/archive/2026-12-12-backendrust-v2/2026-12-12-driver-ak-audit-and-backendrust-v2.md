# BackendRust v2

状态：暂停，归档。原为当前活跃待办，现由
[`docs/progress/2026-12-12.md`](../../../progress/2026-12-12.md) 接替；本文件只用于追溯。

进度归档见 [`docs/progress/README.md`](../../../progress/README.md)。

## 目标要求

前置一、前置二、D2 和第七轮验收修复 Phase 0 都已完成并归档。当前只剩 BackendRust v2：

1. 先讨论并补齐公开 API、事件形式、每盘 commit 生命周期、错误类型和迁移方式。
2. 实现 `Session` / `Disk` / `Media` / `Event`，删除 `BackendContext` 公开面、
   settle/adopt 外壳、`SharedMedia`、bool 包装和测试环境变量钩子。
3. commit 改每盘惰性；页路径与纯直写盘不创建线程；关闭按盘 join 回写。
4. 迁移 `rust-cli`、`tauri-client`；修 BackendRust 测试；补新窗口用例。
5. VM 回归、文档、progress、提交。

本阶段细节未定，讨论完成前不进入实现。组件版本仍为 `0.1.2.2`，不升版、不保留兼容分支。

### 等待用户决策（D1–D5）

- **D1 V10-2 建盘发布窗口**：Starting 期间到达的 TargetRemoved/StopPending 仍会丢；
  Running 发布后、`*out_disk` 之前事件抢跑仍可产生 `*out_disk=0` 或 DiskOnline 排在
  DiskRemoved 后。需要先定“待处理移除”或 CAS 发布契约。
- **D2 V3-2 并发 Create/Remove 契约**：`ControlSessionPublishReady` 发布 Ready 后
  `EndOp` 之前无认领闸门，并行 RemoveDisk/RemoveAll 可在缝里接管 Ready 行。需要先定
  Create 返回成功与盘已被拆的语义。
- **D3 W1-N1 待消费表按盘阶段过滤**：会话级待消费表按 FIFO 取记录，Configuring 盘的
  StopRequest 可被其他盘的 PublishReady 或 POST_EVENT_SLOT 提前取走，产生幽灵 Ready 行。
  需要先定 `TakePendingLocked` 的 DiskId/阶段约束。
- **D4 W6-N1 IMMED 弹出状态**：`START STOP UNIT(IMMED=1, LoEj=1)` 走
  `YdUnitBeginEject(Unit, NULL)`，SRB 状态可能未写。需要先定受理结果出参与
  GOOD/BUSY/资源不足的映射。
- **D5 其余语义改写**：V6-3 RemoveUnit 空快路径等 flush、W8-N1 探针编译断裂、
  W8-N2/V8-4 文档与实现顺序，以及所有文档语义改写。需要先定各项验收口径。

## 当前现状

- 前置一/二、D2 和 Phase 0 已完成：见 `docs/progress/2026-12-12.md`。
- BackendRust 仍以 `BackendContext` + `SharedMedia` + settle/adopt 外壳为公开面；
  staging 归 BackendRust，commit 由单一提交线程执行。
- AppKernel 已删除 staging 记账，写终态通过 `write_event_finished` 通知宿主；
  写事件跟踪只在事件全部 seq 到齐后进入终态，不再保留 finished 环。
- tauri-client 的 `StopPending` 已改为纯通知路径：on_event 已接管 staging，宿主只做
  本地状态收尾，不再调用 `settle_stop_pending`。
- 未覆盖项：`Layer2SlotProbe` 因更早的 `TargetId` → `DiskHandle` 改造仍无法编译，
  属既有漂移，本轮不修。

## 工作内容

1. 讨论并定稿公开 API、事件形式、每盘 commit 生命周期、错误类型、迁移方式。
2. 实现 `Session` / `Disk` / `Media` / `Event`，删除旧公开面与外壳。
3. commit 改每盘惰性；页路径与纯直写盘不创建线程；关闭按盘 join 回写。
4. 迁移 rust-cli、tauri-client，修测试并补新窗口用例。
5. VM 回归、文档、progress、提交。

## 实现细节

- 公开面按 `Session` / `Disk` / `Media` / `Event` 重新定义，删除 `BackendContext`
  包装和 bool 返回值。
- staging 只归 BackendRust；每盘一个 commit 生命周期，惰性创建；页路径和纯直写盘不建
  commit 线程；关闭时按盘 join 回写。
- `Event` 形式、错误类型和 rust-cli / tauri-client 的迁移方式在讨论中定稿。

## 测试工作

- 每盘惰性 commit、页路径/直写盘无线程、关闭 join、事件迁移。
- rust-cli、tauri-client 全量编译与宿主回归；BackendRust 测试更新。
- VM：`normal-20`、`session-close-20`、`system-eject-20`、`concurrency-add-remove`、
  `create-race`、`remove-race`、`close-remove-race`，全部 `errors=0`。
- 全量 200 轮只在发布前或专门查 BUG 时跑。

## 开发原则

引用 [`docs/development/development-principles.md`](../development/development-principles.md)：

1. **极简核心原则**：v2 先讨论再实现，不为未定需求提前写结构；D1–D5 在定稿前不动。
   UI 本轮不涉及。
2. **激进更新原则**：删除 `BackendContext` 公开面、settle/adopt 外壳、`SharedMedia`
   和兼容包装，不保留双 API。
3. **单一来源原则**：staging 只归 BackendRust；每盘 commit 生命周期只有一个持有者。
4. **边界检查原则**：公开入口集中校验配置、句柄和事件；内部不重复兜底。
5. **结构重构与层次依赖原则**：按 `Session/Disk/Media/Event` 分层，不保留中转壳。
6. **删除优先原则**：先删旧公开面再补新结构；新增结构必须说明旧结构为什么不能保留。
7. **测试覆盖原则**：覆盖惰性 commit、关闭 join、迁移后的宿主路径和事件时序。
8. **文档跟随实现原则**：v2 文档在讨论完成后写，不提前写 model.md；代码与 SDK/AGENTS
   同批更新。
9. **语言风格原则**：统一使用 `Session`、`Disk`、`Media`、`Event` 等术语；每句写清
   执行者、动作、对象和结果。
