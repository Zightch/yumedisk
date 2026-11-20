# 第二轮审计整改 TODO（代码 + 文档整理）

本 TODO 承接 2026-11-20 对 `f69fe25..HEAD` 的新代码审计和全量文档放置审计。
本轮修复代码中的并发、状态和边界问题，并把写错层的文档搬回对应层。

执行同时遵循：

- [`docs/development/development-principles.md`](../development/development-principles.md)
- [`docs/development/runtime-structure.md`](../development/runtime-structure.md)
- [`docs/development/workflow.md`](../development/workflow.md)
- [`docs/progress/README.md`](../progress/README.md)

## 1. 目标要求

1. 修复审计列出的全部代码问题：驱动并发与关闭、target 复用、STOP 排水、EjectPending、迟到 ack、宿主 lost-ack、host-media 释放、mkfs 下限、server 旧入口与二次校验、cache/imgfmt 结构问题。
2. 修复文档放置问题：把协议契约从 overview/validation/projects 搬回 protocols，把验证数据搬回 validation，把历史叙述移出主线，把 tmp 归档。
3. 不新增协议命令；`StopPending` 的 attempt 信息使用现有 `Flags`/`Reserved` 字段，不改结构体布局。
4. 每个工作包完成后构建与对应测试通过；驱动包在 W12 构建门中重新构建。
5. 子代理不共享文件、不共享构建目录、不共享 VM；需要跨包修改时停止并在报告中列出。

## 2. 当前现状

- 代码基线：`d888d3d`；相对 `f69fe25` 的 30 个提交已包含 STOP 重命名、KMDF 统一关闭、列表损坏修复和日志缓冲改动。
- 工作树有 3 个未提交删除：`docs/perf-journey.html`、`docs/tmp/todo-memory-disk-io-latency.md`、`docs/tmp/todo-principles-audit-remediation.md`。前两者按 workflow 需要归档而不是直接删除。
- 当前 `docs/tmp/` 没有活跃六板块 TODO；旧草案和暂停 TODO 未归档。
- 审计发现的高风险代码窗口：KMDF 异步 slot 双完成、target 复用无实例号、关闭预算未覆盖 detach、STOP 排水漏掉 denseMem 直写、`EjectPending` 清除过早、迟到 ack 无 attempt 号、rust-cli lost-ack 释放失败只打印、host-media 双重 flush。
- 审计发现的文档错位：validation 写协议契约、projects 写跨组件协议、progress 写设计与待办、tmp 无活跃 TODO、SDK 文档落后于头文件。

## 3. 工作内容

按执行顺序排列，首项为当前优先动作。

1. **W1 KMDF 并发与关闭预算**（`windows/YumeDiskKMDF`）
   - 异步 slot 早退分支与 force-complete 用同一 CAS 决定唯一完成者，消除重复 `WdfRequestComplete`。
   - 关闭预算传入 `ControlTransportRuntimeStop`、`ControlDetachMiniportEndpoint`、`ControlSendMiniportBuffer`；预算用完走 abandon。
   - 删除 `CtrlSessionStateLocked` 和 legacy 注释，合并 `ControlSessionQueryTick`/`ControlSessionNow`。
   - 修正 CloseDoneEvent 预算、三个关闭入口、IRP 所有权的注释。
   - 完成判据：`YumeDiskKMDF.sln` Rebuild 通过；`grep` 无 Locked 写入点、无重复时间 helper。

2. **W2 SCSI 排水与弹出状态**（`windows/YumeDiskSCSI`）
   - target 增加实例号：CreateDisk 递增，PnP 移除、pending I/O 结算、事件投递检查实例号。
   - denseMem 直写增加 per-target in-flight 计数，STOP 水位等待纳入直写。
   - `EjectPending` 只在 target 移除/重置时清除，或在完成 SRB 前清除；失败重试不被上一次完成清零。
   - 修正 `protocol.c` 等注释中的 `Removing`/`EjectPending` 语义。
   - 完成判据：`YumeDiskSCSI.sln` Rebuild 通过；静态检查 target 实例号有读点。

3. **W3 host-media 释放与拆分**（`windows/host-media`、两个宿主的 media 装配）
   - 释放路径只保留一层 flush：外层 `Drop` 等 adopted + cache 后，内层 `Drop` 只销毁资源。
   - `network_media.rs` 拆成 `network/{media,adopted,cache_io,diagnostics}.rs`，`mod.rs` 只装配。
   - `validate_range`、`align_up_capacity_bytes`、`visible_*_length` 收成 crate 内共用函数，统一 checked conversion。
   - 删除 tauri/rust-cli 的 3 个 `pub use` shim，调用方直接使用 `host_media::`。
   - `state/disk_runtime.rs` 的 `set_memory_invalid`/`set_network_invalid` 合并到 `set_invalid`。
   - 完成判据：host-media、rust-cli、tauri `cargo test` 通过；`grep` 无旧导入 shim。

4. **W4 server 状态与入口**（`server/internal/gateway`、`server/internal/storer`、新建 `server/internal/sessionstatus`）
   - 删除 `RuntimeIndex` 接口和 Handler 的三处 nil 判断，直接持有 `*NoticeRuntime`。
   - `sessionstatus` 移到 `server/internal/sessionstatus`，gateway 与 storer 都向下依赖。
   - 删除 `HandlePayload`/`ContextParent` 回退入口，测试改走 `frameclass.ClassifyFrame` + `HandleFrame`。
   - 删除响应头、心跳、close notice 的二次形状校验；删除 `handleSessionOpen` 的未用 body 参数。
   - 补 compact mismatch 的 wire status 行为测试。
   - 完成判据：`go build ./... && go vet ./internal/... && go test ./...` 通过。

5. **W5 sessionio 结构与测试**（`server/internal/sessionio`）
   - `heartbeat_lane.go`、`lifecycle_lane.go` 收成 `sessionio/lane/`，用窄接口承接。
   - `runtime_test.go` 按 read loop、data scheduler、close barrier 拆文件。
   - 完成判据：`go test ./...` 通过；包根不再平铺两个 lane。

6. **W6 cache 结构**（`cache/src`）
   - `worker/jobs.rs` 改名为 `helpers.rs`（或并入 executor/scheduler），消除与 `orchestration/jobs.rs` 的重名。
   - `live_count()` 返回唯一 block_index 序列，或明确“迁移先删后插”的前提并加断言。
   - executor 的 materialize/drain 共用“整块覆盖或读右块再 overlay”的 helper。
   - 完成判据：`cargo test` 通过；无重复实现。

7. **W7 mkfs/imgfmt/compact**（`mkfs`、`imgfmt`、`compact/rust`）
   - mkfs 的 64 MiB 约束改查 `layout->partition_size_bytes`，只保留一个校验入口。
   - MFT bitmap 构造收成 `ntfs_build_mft_bitmap`，format/mft 两处调用。
   - imgfmt 文件去掉目录内重复前缀；`read_le32` 收进 internal header；删除 `data_alignment` 死字段和未使用 include。
   - `img_open` 与 VDI 打开层的 host_io 回调校验只保留一处，`resize` 只在创建/分配路径要求。
   - `compact/rust/src/transform.rs` 注释改为版本 2/3。
   - 完成判据：imgfmt/mkfs CMake 构建、compact `cargo test` 通过；mkfs 冒烟 64/63 MiB 与 sector-size 用例符合预期。

8. **W8 STOP 事件 attempt id**（`windows/shared`、`windows/YumeDiskSCSI`、`windows/AppKernel`）
   - 依赖 W1、W2。`YUMEDISK_DISK_EVENT.Flags` 携带 attempt，`YUMEDISK_ADOPT_STAGING_ACK.Reserved` 回显；驱动只接受当前 attempt。
   - AppKernel 转发事件时保留 attempt；BackendRust 的 `ManagedDiskEvent` 增加 attempt 字段（不改 wire 布局）。
   - 完成判据：两个驱动 `.sln` 构建通过；静态检查 attempt 在 event/ack 两侧都有读写点。

9. **W9 宿主共享 settle 与 lost-ack**（`windows/BackendRust`、`windows/tauri-client/src-tauri`、`windows/rust-cli`）
   - 依赖 W8。BackendRust 提供 `settle_stop_pending(target, timeout) -> { Adopted, Rejected, AckLost }`，内部完成 adopt + ack + attempt 回显。
   - tauri 与 rust-cli 都调用同一 helper；tauri 的 Syncing/Invalid 策略和 rust-cli 的释放策略只在结果映射处分叉。
   - rust-cli 的 lost-ack + remove 失败必须停用该盘并上报，不能只打印。
   - 补测试：ack 丢失 + remove 失败、ack 丢失 + 网络媒体 Syncing、adopt 失败用真实 target。
   - 完成判据：三个 crate `cargo test` 通过。

10. **W10 AppKernel 死 API**（`windows/AppKernel`）
    - 删除 `AkDetachDisk`/`AkDiskDetach` 及头文件声明，更新 SDK/设计文档（文档在 W13）。
    - 完成判据：AppKernel 构建通过；全仓无 `AkDetachDisk` 调用。

11. **W11 探针覆盖**（`windows/Layer2SlotProbe`、`windows/Layer3AppKernelProbe`）
    - 依赖 W8。Layer2 增加 create→remove→create 同 target 循环，并在第一次 StopPending 上延迟 ack；回显 attempt。
    - Layer3 把 “adopt requests” 计数改为 `stop_pending_events`，并处理 attempt。
    - 完成判据：两个 `.vcxproj` 构建通过；静态检查覆盖新路径。

12. **W12 构建与测试门**（不改文件）
    - 依赖 W1–W11。按第 5 节顺序执行全量构建与测试。
    - 完成判据：全部退出码 0，静态检查无旧符号。

13. **W13 组件文档**（代码目录内文档）
    - `windows/AppKernel/AppKernel-SDK文档.md`、`AppKernel设计文档.md`：版本 0.1.2.1、`StopPending`/`TargetRemoved`、`AkReportStagingAdopted`、删除 `AkDetachDisk`、删除单槽写路径。
    - `windows/BackendRust/README.md` 只留构建入口；SDK 补 settle API 和 attempt。
    - `cache/cache-SDK文档.md` 补全公开面；`compact/docs/policy.md` 删除与“默认不选 chunked-flate”矛盾的档位表；`compact/README.md` 与 projects/compact 去重。
    - 驱动/`setup`/`YumeDiskCert` README 的签名与打包步骤收口；`rust-cli/AGENTS.md`、`BackendRust/AGENTS.md` 更新目录说明；探针 README 更新 attempt。
    - 完成判据：文档与头文件/代码一致，无已删除 API。

14. **W14 核心层文档**（`docs/README.md`、`overview`、`development`、`rules`、`protocols`、`public`、根 `README.md`）
    - 删除历史叙述（`project-scope:94`、`docs/README:3`、`command-set:39-43`）。
    - 协议命令唯一归属 `command-set.md`；60 KiB 归 `data-plane.md`，65536 归 `transport.md`；denseMem 归 `architecture.md`。
    - 修正 `client-gateway.md` 的 `protocol_version` 为 4、根 README 的 `READ_ACK` 和 progress 事实来源表述。
    - `rules/README.md` 只留文档/UI 规则；`development/runtime-structure.md` 的子系统常量移到 projects。
    - 完成判据：核心层无重复命令表、无历史旧模型、索引完整。

15. **W15 项目与验证文档**（`docs/projects`、`docs/validation`）
    - `validation/Windows驱动问题排查笔记.md` §3.12/§5 的契约移到 `protocols/driver-app/io-lifecycle.md`，只留实测。
    - `validation/YDDR诊断日志分析.md` 主体移到新建 `docs/projects/yddr/`，删除已删除命令。
    - `projects/server/network.md`、`projects/rust-cli/network.md` 的协议规则移回 `protocols/network`；项目页只留实现策略。
    - `projects/tauri-client/README.md` 的 YDDR 启动与浏览器导入移到独立文档；`projects/cache/perf.md` 日期数据移到 validation；imgfmt/mkfs 验证段移到 validation；element-overrides 历史移出。
    - `projects/README.md` 增加组件内文档入口。
    - 完成判据：项目层不再定义跨组件协议，验证层不再写当前契约。

16. **W16 tmp、进度与归档**（`docs/tmp`、`docs/progress`）
    - 归档 `todo-memory-disk-io-latency.md`、`todo-principles-audit-remediation.md`（内容从 `HEAD` 取），各加 README；`perf-journey.html` 保持删除。
    - 归档 panel、imgfmt 草案、cache-cpu 暂停 TODO；宣传材料移出技术文档。
    - 补 `docs/tmp/archive/2026-11-14-module-boundaries/README.md`，修正两个 archive README 的失效链接，新增 `docs/tmp/archive/README.md`。
    - `docs/progress/2026-11-19.md`、`2026-11-20.md` 删除未完成项与设计论证，只留完成事实；修正被删除 TODO 的引用。
    - 建立新的活跃六板块 TODO 或明确当前无活跃 TODO。
    - 完成判据：归档链接有效，progress 无“下一步/待补”。

17. **W17 最终检查**
    - 依赖 W12。重跑全量构建、测试、文档 grep 和链接检查；汇总残留问题。

## 4. 实现细节

**AOE 网络**

```mermaid
flowchart TD
    subgraph G1["第一批：可并行"]
        W1["W1 KMDF 并发与关闭预算"]
        W2["W2 SCSI 排水与弹出状态"]
        W3["W3 host-media 释放与拆分"]
        W4["W4 server 状态与入口"]
        W5["W5 sessionio 结构与测试"]
        W6["W6 cache 结构"]
        W7["W7 mkfs/imgfmt/compact"]
    end

    subgraph G2["第二批"]
        W8["W8 STOP attempt id<br/>shared + SCSI + AppKernel"]
    end

    subgraph G3["第三批：可并行"]
        W9["W9 宿主共享 settle 与 lost-ack"]
        W10["W10 AppKernel 死 API"]
        W11["W11 探针覆盖"]
        W12["W12 构建与测试门"]
    end

    subgraph G4["第四批：可并行"]
        W13["W13 组件文档"]
        W14["W14 核心层文档"]
        W15["W15 项目与验证文档"]
        W16["W16 tmp、进度与归档"]
    end

    W17["W17 最终检查"]

    W1 --> W8
    W2 --> W8
    W8 --> W9
    W8 --> W11
    W8 --> W10
    W9 --> W12
    W10 --> W12
    W11 --> W12
    W1 & W2 & W3 & W4 & W5 & W6 & W7 & W8 & W9 & W10 & W11 --> W13
    W1 & W2 & W3 & W4 & W5 & W6 & W7 & W8 & W9 & W10 & W11 --> W14
    W1 & W2 & W3 & W4 & W5 & W6 & W7 & W8 & W9 & W10 & W11 --> W15
    W13 & W14 & W15 --> W16
    W12 --> W17
```

**文件所有权**

| 包 | 独占路径 | 不碰 |
| --- | --- | --- |
| W1 | `windows/YumeDiskKMDF` | SCSI、AppKernel、shared |
| W2 | `windows/YumeDiskSCSI` | KMDF、AppKernel、shared |
| W3 | `windows/host-media`；tauri `backend/network_media.rs`/`raw_file_media.rs`/`persistence_service.rs`/`network/runtime_flow/mod.rs`/`state/disk_runtime.rs`；rust-cli `cli/local/raw_file_media.rs`/`cli/local/mod.rs` | BackendRust、network-core |
| W4 | `server/internal/gateway`、`server/internal/storer`、新建 `server/internal/sessionstatus` | `server/internal/sessionio` |
| W5 | `server/internal/sessionio` | 其他 server 包 |
| W6 | `cache/src` | `cache/cache-SDK文档.md`（W13） |
| W7 | `mkfs`、`imgfmt`、`compact/rust/src/transform.rs` | compact 其他文件、docs |
| W8 | `windows/shared`、`windows/YumeDiskSCSI`、`windows/AppKernel` | 两个宿主、探针 |
| W9 | `windows/BackendRust`、tauri `workflow/backend_runtime/mod.rs`、rust-cli `cli/host` | host-media、探针 |
| W10 | `windows/AppKernel` | 头文件事件部分归 W8 |
| W11 | `windows/Layer2SlotProbe`、`windows/Layer3AppKernelProbe` | 驱动、shared |
| W12 | 不改文件 | — |
| W13 | 代码目录内 `*.md`（AppKernel/BackendRust/cache/compact/驱动/setup/probes/AGENTS） | `docs/` |
| W14 | `docs/README.md`、`docs/overview`、`docs/development`、`docs/rules`、`docs/protocols`、`docs/public`、根 `README.md` | `docs/projects`、`docs/validation` |
| W15 | `docs/projects`、`docs/validation` | `docs/tmp`、`docs/progress` |
| W16 | `docs/tmp`、`docs/progress` | 其他 docs |
| W17 | 不改文件 | — |

**禁止并发的组合**

1. W1 与 W2 可以并行；W8 必须等两者完成，因为会改 SCSI 的 event/defs 和 shared 头。
2. W8 与 W9/W10/W11：attempt 字段和 AppKernel 头文件是共同前置，三者必须等 W8。
3. W3 与 W9：二者都会改 tauri/rust-cli 的 media 装配与宿主释放路径；W3 在前，W9 最后统一 settle 时只改 workflow/host。
4. W4 与 W5：W4 会移动 `sessionstatus` 和调用方，W5 只动 sessionio 内部；可以并行，但 W5 不得改 `sessionstatus`。
5. W13–W16 与任何代码包：文档必须描述最终实现。
6. W12 与任何代码包：构建门必须在代码完成后。

**提交与冲突规则**

- 子代理不执行任何 `git` 命令；主进程按包路径单独提交。
- 子代理只改所有权表内的路径；跨包需求写进报告，不擅自改。
- 工作包内先修行为，再删旧结构；每完成一个子步骤构建一次。
- 不运行 `cargo fmt --all`、`gofmt ./...` 或全仓格式化；只格式化自己的文件。
- 不修改用户工作树中已删除的三个文件；W16 只从 `HEAD` 取内容写入归档目录。

## 5. 测试工作

**W1/W2/W8**：两个驱动 `.sln` Release x64 Rebuild；`grep` 检查 Locked、Generation、attempt、EjectPending；W11 的探针构建。

**W3/W9**：`windows/host-media`、`windows/rust-cli`、`windows/tauri-client/src-tauri` 的 `cargo test --offline`；W9 新增 lost-ack/remove 失败/真实 target adopt 失败用例。

**W4/W5**：`cd server && go build ./... && go vet ./internal/... && go test ./...`；compact mismatch、pause drain、payload 入口迁移。

**W6**：`cd cache && cargo test`；`live_count` 唯一性、materialize/drain 共用 helper。

**W7**：imgfmt/mkfs CMake Debug 构建；compact `cargo test`；mkfs 冒烟 `--new 64`、`--new 63`、`--sector-size 1024`。

**W10/W11**：AppKernel 构建；两个探针 `.vcxproj` Rebuild；`grep` 无 AkDetachDisk。

**W12**：按 server → cache → compact → imgfmt → mkfs → network-core → BackendRust → host-media → rust-cli → tauri → 两个驱动 `.sln` → 两个探针执行。

**W13–W16**：
- `grep` 主文档无 `QUERY_DEBUG_STATE`、`AdoptRequest`、`last_write_activity_ms`、`POST_WRITE_SLOT`、`0.1.2.0`、`alpha6.0`（progress/tmp 历史除外）。
- 检查 `docs/tmp` 归档 README、失效链接、索引条目。
- 检查 `docs/protocols/network/client-gateway.md` 的版本值为 4。

**W17**：重跑 W12 和文档检查。

## 6. 开发原则

本轮逐条遵循 [`docs/development/development-principles.md`](../development/development-principles.md)：

- **1. 极简核心**：只为已发生的审计问题加代码；attempt 使用现有 `Flags`/`Reserved`，不新增协议字段；删除 `RuntimeIndex`、payload 回退、媒体 shim 等无收益抽象。
- **2. 激进更新**：`HandlePayload`、`RuntimeIndex`、`set_memory_invalid/set_network_invalid`、`AkDetachDisk`、单槽写残留、旧 media shim 直接删除；不保留兼容壳。
- **3. 单一来源**：target 实例号、STOP attempt、宿主 settle、host-media 释放、sessionstatus、writer 职责、cache dirty 计数各只保留一处。
- **4. 边界检查**：target 可见性、STOP 排水、ack 窗口、mkfs 容量、host_io 回调、ClassifyFrame 形状校验各自只有一个入口。
- **5. 结构重构与层次依赖**：host-media 拆文件、sessionio lane 子包、imgfmt 去前缀、cache worker 目录；Go 包保持单向依赖，storer 不依赖 gateway。
- **6. 删除优先**：每包先删旧路径再补新逻辑；死字段、死枚举、死 API、重复 helper 一并删除。
- **7. 测试覆盖**：并发、关闭、lost-ack、target 复用、mkfs 边界、文档归档必须有自动化用例或构建门；驱动无单测的部分由 W11 探针和 W12 构建门承担。
- **8. 文档跟随实现**：W13–W16 只写最终状态；SDK 与头文件一致；协议契约只留 protocols；进度只留完成事实。
- **9. 语言风格**：注释和文档写执行者、动作、对象、结果；删除“停泊”“落地”“收摊”等比喻，事件名/状态名保留英文。

本轮附加约束：

- 不改 `StopPending` 编号和结构体布局；attempt 只使用现有字段。
- 不修改用户已删除的三个文件本身；W16 从 `HEAD` 复制到 archive。
- 子代理不使用 VM；所有实机验证仍由后续单独门禁承担。
