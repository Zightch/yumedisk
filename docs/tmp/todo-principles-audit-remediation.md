# 开发原则审计整改 TODO

本 TODO 承接 2026-11-19 的全项目原则审计，把审计结论落成可并行执行的工作包。
本轮只修行为、结构、死代码和文档偏离，不新增功能，不改 wire format。

执行同时遵循：

- [`docs/development/development-principles.md`](../development/development-principles.md)
- [`docs/development/runtime-structure.md`](../development/runtime-structure.md)
- [`docs/development/workflow.md`](../development/workflow.md)
- [`docs/progress/README.md`](../progress/README.md)

## 1. 目标要求

1. 消除审计清单中除保留项外的全部偏离。行为类问题先于结构类问题，结构类问题先于文档类问题。
2. 每个工作包完成后，所属组件构建通过、对应测试通过；驱动包在 VM 上做一次系统弹出与本地弹出回归。
3. 不新增协议命令、不修改现有命令的 wire 布局、不改 UI 文案、不新增配置项。
4. 本轮保留不动，不因审计结论修改：
   - `CreateFileFormat` / `img_format_kind` 中的 `VMDK/VHD/VHDX/QCOW2` 枚举与置灰项；
   - 前端解释性文案与 `ui-design.md` 之外的 UI 代码；
   - `mkfs` 和 `imgfmt` 的测试补齐；
   - `docs/tmp/` 现有文件的内容与归档状态。
5. 审计清单里没有列入本轮工作包的条目，必须在本文档的“当前现状”中写明暂缓原因，不允许静默消失。
6. `Layer2SlotProbe` 保留，按当前唯一的批量协议改写；`Layer3AppKernelProbe` 同步更新，使其能处理 `AdoptRequest` 并覆盖直连媒体路径。两个探针都不删除。
7. 子代理之间不共享文件、不共享构建目录、不共享 VM。发现需要改其他包的文件时停止并在本文档登记，不跨包修改。

## 2. 当前现状

审计结论和逐条证据见本轮审计输出；需要在本轮修复的偏离按组件分布如下。

- 接管（adopt）错误出口不唯一：media 接管失败被当成成功 ack，随后 `staging.clear_locked()` 删除已 ack 的写。
- `rust-cli` 只打印盘事件，没有接管和 ack，系统弹出在 CLI 宿主下必然超时。
- 驱动系统移除的两个入口只投事件，不结算在途 I/O；事件槽只保留最新一条，`AdoptRequest` 可被覆盖。
- 客户端清理先注销 session 再判断 `is_syncing`；本地盘弹出没有后端 busy 检查。
- `last_write_activity_ms`、连接映射、通知运行时、session 错误映射、注册状态、`NetworkMedia`、`RAW` media 都存在双份实现。
- `cache` 有未参与编译的 `right_io.rs`、被 `allow(dead_code)` 掩盖的死符号、无等待者的 condvar。
- 协议与主线文档仍描述已被替换的行为和已删除的命令。
- `Layer2SlotProbe` 仍按单槽协议（`POST_READ_SLOT` / `POST_WRITE_SLOT` / `READ_ACK` / `WRITE_ACK` / `QUERY_DEBUG_STATE`）发请求，这些命令已经从共享头删除；`Layer3AppKernelProbe` 的 `on_event` 是空实现，收到 `AdoptRequest` 不会回 `AkReportStagingAdopted`，系统弹出会超时。

本轮暂缓的审计条目：

| 条目 | 暂缓原因 |
| --- | --- |
| 未实现格式枚举（`VMDK/VHD/VHDX/QCOW2`） | 用户明确保留 |
| UI 解释性文案 | 用户明确保留 |
| `mkfs` / `imgfmt` 自动化测试 | 用户明确保留 |
| `docs/tmp/` 现有待办与草稿的归档 | 用户明确保留 |
| 策略页能力位 `SafeRemovalRequired` 的实机取值 | 需要 VM 与注册表观测，不在本轮代码范围 |
| `compact` 的 `RegionPolicy` / `AdaptivePolicy` 是否有生产用途 | 属于产品取舍，先保留 |

验证环境：

- 驱动构建用 VS2026（`msbuild ... /p:ApiValidator_Enable=false`），安装包用 `windows/setup/build.ps1`。
- Rust 组件各自独立 crate，`network-core` / `BackendRust` / `cache` 被 `rust-cli` 和 `tauri-client` 同时引用。
- VM 只有 `vm_win11` 一套，同一时间只允许一个工作包使用；本轮只由验证门使用。

## 3. 工作内容

按执行顺序排列，首项是当前优先动作。W1–W6 为一个并行批次；W7–W8 为第二批次；W9–W10 为第三批次；W11 为最后的独占验证。

1. **W1 后端接管正确性**（`windows/BackendRust`、`windows/tauri-client/src-tauri/src/backend/network_media.rs`、`workflow/backend_runtime/mod.rs`、`backend/disk_service/activity.rs`）
   - 接管失败返回可区分的结果，调用方回失败状态且不删除 target；只读盘空接管返回成功 0 条。
   - 接管成功后按移出的 fragment 数扣减 `backlog.pending`。
   - 删除 `last_write_activity_ms`（字段、原子变量、写入、快照、测试断言），`activity.rs` 只保留一个 busy 判定函数。
   - 删除无调用方的 `detach_managed_disk_with_media`、公开的 `remove_all_managed_disks`；盘事件日志按事件类型名输出。
   - 完成判据：`cargo test -p backend_rust` 与 tauri 后端测试通过；新增接管成功、失败、空接管、只读、pending 归零用例。

2. **W2 rust-cli 接管**（`windows/rust-cli/src`）
   - 在盘事件消费处实现 `AdoptRequest` → `adopt_managed_disk_staging` → `report_managed_disk_staging_adopted`，失败按失败状态回 ack。
   - 不修改 `network/network_media.rs`，接管走 `Media::adopt_pending` 默认实现。
   - 完成判据：`cargo test` 通过；新增 AdoptRequest 成功与失败两条用例。

3. **W3 驱动与 AppKernel 语义**（`windows/YumeDiskSCSI`、`windows/AppKernel`）
   - 系统移除的两个入口收敛到一个结算函数，改用 `DiskCompleteTargetPendingWithEvent`。
   - 事件槽按 `EventKind` 分别 latch，`AdoptRequest` 不被 `TargetRemoved` 覆盖。
   - `Removing` 或等价状态在读写入口统一检查；弹出排空期间拒绝新请求。
   - flush/弹出使用入队水位，而不是只看当前 `PendingWriteCount`。
   - `MODE SELECT(10)` 按 10 字节参数头解析。
   - 删除单槽写路径（`POST_WRITE_SLOT` / `SUBMIT_SLOT` 的写分支）、`AkProtocolPreparePostWriteSlot`、`windows/shared/yumedisk_proto.h` 中对应的命令号与 `YUMEDISK_SUBMIT_SLOT` 结构、只写不读字段、无调用方函数、重复头文件声明。
   - 完成判据：两个 `.sln` Release x64 构建通过；`go`/Rust 侧不因头文件变化产生编译错误。

   **W3B 探针改写**（`windows/Layer2SlotProbe`、`windows/Layer3AppKernelProbe`，与 W3 并行，文件不重叠）
   - `Layer2SlotProbe` 改为当前唯一的批量协议：`READ_BATCH` 携带上一批读 ack，`WRITE_BATCH` 携带写 ack（可用 `WRITE_ACK_FLAG_DIRECT` 让驱动直接写回 probe 缓冲），独立 `WRITE_ACK_BATCH` 只保留为 flush 用例；提交并循环投递盘级事件槽，收到 `AdoptRequest` 时回 `YumeDiskCommandAdoptStagingAck`（probe 没有 staging，回 0 条成功）。
   - 删除 probe 中的 `QueryDebugState`、`PostReadSlot`、`ReadAck` 等旧命令和对应打印；保留心跳、盘创建/删除、控制台计数。
   - `Layer3AppKernelProbe` 的 `on_event` 处理 `AkDiskEventAdoptRequest`，调用 `AkReportStagingAdopted`；补齐 `read_source` / `write_target` / `release_read_sources` / `release_write_targets`，让探针实际走直连媒体路径；事件需要拿回 `AK_DISK` 句柄，句柄由创建路径存入 `ProbeRuntime`。
   - 两个 README 按新行为改写，写明事件的 ack 方向与 DIRECT 标志的含义。
   - 完成判据：两个 `.vcxproj` Release x64 构建通过；`grep -rn "QueryDebugState\\|PostReadSlot\\|ReadAck" windows/Layer2SlotProbe` 无命中；`Layer3AppKernelProbe` 中 `AkReportStagingAdopted` 有调用点。

4. **W4 cache 清理与拆分**（`cache/src`、`cache/cache-SDK文档.md`）
   - 删除 `right_io.rs`、全部 `#[allow(dead_code)]` 及其掩盖的死符号、无等待者的 `send_changed`、只写不读的 `last_update_at`。
   - `dirty_block_count` 按 `block_index` 去重；诊断字段语义在文档中写明。
   - `worker.rs` 收成 `orchestration/worker/` 目录（spawn / scheduler / executor / send / jobs）。
   - 补 TTL 到期、诊断字段、flush 失败期间 busy 为真的测试。
   - 完成判据：`cargo test` 通过；`right_io` 相关 SDK 段落删除。

5. **W5 server 状态唯一化与校验去重**（`server/internal/gateway`、`server/internal/storer`、`server/internal/config`）
   - 删除 `connection_aliases.go`，调用方直接使用 `gateway/client/connection`。
   - 连接 ID 到 runtime 只保留一份索引。
   - gateway 与 whole 的通知运行时收敛为一个组件。
   - session 错误到协议状态只保留一张映射表，补齐 `ErrCompactVersionMismatch` / `ErrSessionPaused` / `ErrSessionActive`。
   - 删除 `ClassifyFrame` 之外重复的形状校验，handler 只保留状态检查。
   - 注册状态只保留一个来源；`NetworkConfig` 收成单个 bool。
   - 删除仅测试使用的生产接口（`Registry.AttachConnection`、`Handler.Bind` 等）。
   - 完成判据：`go build ./... && go test ./...` 通过；`sessionio` 以外的包不出现编译错误。

6. **W6 compact 注释与 mkfs/imgfmt 修复**（`compact/`、`mkfs/`、`imgfmt/`）
   - compact：码 5/6、transform 的注释改为“版本 2/3”；`adaptive.rs` 注释改为 4 KiB；`policy.md` 的采样成本与文件路径改正。
   - imgfmt：VDI 签名与前头常量、头字段偏移只保留一份；`img_*` 文件收成 `src/img/` 或等价目录。
   - mkfs：`FILE_NAME` 载荷构造收敛为一个函数；CLI 在入口校验 NTFS 的扇区与容量下限，`new_size_mib` 做乘法溢出检查。
   - 删除无消费者的 `img_file_open_result`、`layout.total_bytes`。
   - 最后按最小组件拆 `imgfmt_vdi.c` 与 `format.c`，每次拆分后构建通过再拆下一块。
   - 完成判据：`cmake --build` 通过；`mkfs` 对 RAW 镜像做一次格式化冒烟。

7. **W7 sessionio 结构重构**（`server/internal/sessionio`）
   - 依赖 W5 完成，避免与 W5 同时改 `sessionio` 的对外名称。
   - `capacity*` 收成 `sessionio/capacity/`；`priority_writer` / `notice_gate` 收成 `sessionio/writer/`；`classifier` 收成 `sessionio/frameclass/`，同步修改所有调用方。
   - `runtime.go` 按读循环、scheduler、close barrier 拆文件。
   - 删除 `Handler` / `GenericProfile` 回退路径，只接受 `FrameHandler`。
   - 完成判据：`go build ./... && go test ./...` 通过；文档中的 worker 数与状态归属在 W9 同步。

8. **W8 共享宿主适配层**（新建 `windows/host-media`，修改两个宿主的 `Cargo.toml`）
   - 依赖 W1、W2 完成。
   - 把 `NetworkMedia` 与 `raw_file_media` 的公共实现下沉到一个 crate，两个宿主只保留装配代码。
   - 删除两份重复文件；`NetworkMedia` 必须包含接管队列，`rust-cli` 因此获得非阻塞接管。
   - 完成判据：`windows/host-media`、`windows/rust-cli`、`windows/tauri-client/src-tauri` 的 `cargo test` 通过。

9. **W9 文档同步与仓库卫生**（`docs/`、`windows/BackendRust/BackendRust-SDK文档.md`、仓库根）
   - 只在 W1–W8 与 W3B 完成后执行，按最终实现改写：组件版本、命令表、`io-lifecycle` 弹出与接管、并发文档、架构文档、运行结构、tauri 网络文档、BackendRust SDK、cache 项目文档、排障笔记、失效链接。
   - 删除 `tools/io-pending-lab`；检查 `.gitignore`。
   - 修正 `docs/progress/README.md` 的最新归档与用词；把 `2026-11-19` 中的“下一步/待补”改写为已完成事实或删除。
   - 不修改 `docs/tmp/` 现有文件。
   - 完成判据：主线文档不再出现已删除的 `QUERY_DEBUG_STATE`、`last_write_activity_ms`、2 秒保持窗口、`0.1.2.0`、`alpha6.0`。

10. **W10 构建与测试门**（不改文件）
    - 依赖 W1–W8 与 W3B 完成；与 W9 并行。
    - 依次执行第 5 节的构建与测试命令，汇总失败项并按工作包回退给对应子代理。
    - 完成判据：第 5 节所有命令退出码为 0，或失败项有明确的归属与复测记录。

11. **W11 VM 联调（独占）**
    - 依赖 W10 通过。
    - 同一时间只有本工作包使用 `vm_win11` / `vm_win11-admin`；其它工作包不得启动 VM 或安装驱动。
    - 按第 5 节的联调用例执行，逐条记录结果。

## 4. 实现细节

**AOE 网络**

```mermaid
flowchart TD
    subgraph WAVE1["第一批：可并行"]
        W1["W1 后端接管<br/>BackendRust + tauri"]
        W2["W2 rust-cli 接管"]
        W3["W3 驱动与 AppKernel"]
        W3B["W3B 探针改写<br/>Layer2 / Layer3"]
        W4["W4 cache 清理与拆分"]
        W5["W5 server 状态唯一化"]
        W6["W6 compact / mkfs / imgfmt"]
    end

    subgraph WAVE2["第二批：可并行"]
        W7["W7 sessionio 结构重构"]
        W8["W8 共享宿主适配层"]
    end

    subgraph WAVE3["第三批：可并行"]
        W9["W9 文档同步与仓库卫生"]
        W10["W10 构建与测试门"]
    end

    W11["W11 VM 联调<br/>独占"]

    W5 --> W7
    W1 --> W8
    W2 --> W8

    W1 & W2 & W3 & W3B & W4 & W5 & W6 & W7 & W8 --> W9
    W1 & W2 & W3 & W3B & W4 & W5 & W6 & W7 & W8 --> W10
    W9 --> W11
    W10 --> W11
```

依赖边：

| 工作包 | 前置 | 原因 |
| --- | --- | --- |
| W3B | 无 | 只依赖共享头里已经存在的批量协议与事件结构，与 W3 的驱动内部改动不共享文件 |
| W7 | W5 | W5 删除/改名 `sessionio` 的对外使用点，W7 再移动包结构，避免两边同时改同一批 import |
| W8 | W1、W2 | 接管语义和 rust-cli 事件处理确定后，才能抽出唯一的适配层 |
| W9 | W1–W8、W3B | 文档只描述最终实现 |
| W10 | W1–W8、W3B | 构建门必须覆盖全部改动 |
| W11 | W9、W10 | 驱动、宿主与探针都必须先构建通过 |

**文件所有权**

| 工作包 | 独占路径 | 不碰 |
| --- | --- | --- |
| W1 | `windows/BackendRust/src`；`windows/tauri-client/src-tauri/src/backend/network_media.rs`、`backend/disk_service/activity.rs`、`workflow/backend_runtime/mod.rs` | 其余 tauri 文件、`rust-cli` |
| W2 | `windows/rust-cli/src/cli/host`、`src/cli/shell` | `rust-cli/src/network` |
| W3 | `windows/YumeDiskSCSI`、`windows/AppKernel`、`windows/shared`（只删除单槽写命令与相关结构） | 两个探针、其它 Windows 项目 |
| W3B | `windows/Layer2SlotProbe`、`windows/Layer3AppKernelProbe` | 驱动、AppKernel、`windows/shared` |
| W4 | `cache/src`、`cache/cache-SDK文档.md` | `docs/projects/cache` |
| W5 | `server/internal/gateway`、`server/internal/storer`、`server/internal/config` | `server/internal/sessionio` |
| W6 | `compact/`、`mkfs/`、`imgfmt/` | `docs/` |
| W7 | `server/internal/sessionio` | 其它 server 包 |
| W8 | 新建 `windows/host-media`、两个宿主的 `Cargo.toml`、删除重复 media 文件 | `BackendRust/src`、`network-core/src` |
| W9 | `docs/`、`windows/BackendRust/BackendRust-SDK文档.md`、`tools/`、`.gitignore` | 所有源码 |
| W10/W11 | 不改文件 | — |

**禁止并发的组合**

1. W1/W2 与 W8：三者都会改 `NetworkMedia` 的接管路径。
2. W3 与任何第二份驱动或共享头改动：驱动没有自动化测试，两份改动同时进工作树无法定位回归。W3B 只改两个探针项目，允许与 W3 并行，但不能改 `windows/shared` 或驱动。
3. W5 与 W7：W7 会移动 `sessionio` 的包结构，W5 仍在使用这些名字。
4. W9 与任何源码工作包：文档必须描述最终实现，不能追着改。
5. W11 与任何工作包：VM 和驱动安装是独占资源。

**提交与冲突规则**

- 子代理不执行任何 `git` 命令；由主进程在每个工作包完成后按该包路径单独提交。
- 子代理只改“文件所有权”表中属于自己的路径；需要跨包修改时停止，把需求写进本文档的“当前现状”，不擅自改。
- 工作包内按“行为修复 → 删除 → 结构拆分”的顺序提交，一个工作包至少两次提交：一次行为/删除，一次结构。
- 同一 crate 的 `cargo` 构建可以并行，目标目录锁由 cargo 自行等待；不允许手工删除别人的 `target/`。
- 公共接口只减不增：本轮不新增 `pub` 类型或函数，除 W8 新建 crate 的必要入口。

**各包实现约束**

- W1：接管失败用 `Option`/`Result` 表达，不新增状态枚举；只读盘空接管在 `NetworkMedia` 层返回 `Ok(0)`。
- W2：事件处理放在现有 `poll`/`reap` 路径，不新增线程。
- W3：事件槽按 `EventKind` 分开存储，字段放在现有 `YUME_DISK` 内；不新增 IRP 或 work item；单槽写删除后 `POST_WRITE_SLOT` 命令号不再使用。
- W4：`dirty_block_count` 的去重只改计数，不改 `is_busy` 语义；`worker.rs` 拆分不改变 job 顺序与唤醒条件。
- W5：错误映射表放在 `session` 或 `proto` 的单一位置，两个方向共用；通知运行时抽成一个结构，gateway/whole 只注入 handler 和日志前缀。
- W6：VDI 探测常量只放在 `src/vdi`，`img_open.c` 通过一个探测函数调用；`FILE_NAME` 只保留一个构造器；拆大文件时不改任何格式字段。
- W7：目录重构后对外只暴露一层入口；不允许保留同名别名转发。
- W8：新 crate 只依赖 `backend_rust`、`network_core`、`cache`，不依赖 `tauri` 或 `clap`。
- W9：删除优先，不保留“旧说法”段落；版本号以 `windows/shared/yumedisk_proto.h`、`CLIENT_VERSION`、`setup/config.txt` 为准。

## 5. 测试工作

**W1**

- `cd windows/BackendRust && cargo test`
- `cd windows/tauri-client/src-tauri && cargo test`
- 用例：接管成功（记录进入 media、返回 accepted 数）；接管失败（记录回到 staging、调用方不删除 target）；只读盘空接管成功；接管后 `pending_write_fragments == 0`；快照不再包含 `last_write_activity_ms`；盘事件日志包含 `TargetRemoved` / `AdoptRequest` 名称。

**W2**

- `cd windows/rust-cli && cargo test`
- 用例：`AdoptRequest` 事件触发接管并回 ack；接管失败回非零状态；事件循环不因接管阻塞而丢后续事件。

**W3**

- `msbuild windows\YumeDiskSCSI\YumeDiskSCSI.sln /t:Rebuild /p:Configuration=Release /p:Platform=x64 /p:ApiValidator_Enable=false`
- `msbuild windows\YumeDiskKMDF\YumeDiskKMDF.sln /t:Rebuild /p:Configuration=Release /p:Platform=x64 /p:ApiValidator_Enable=false`
- 静态检查：`grep -rn "Removing" windows/YumeDiskSCSI` 必须有读点；`grep -rn "DiskCompleteTargetPendingWithEvent"` 必须有调用点；`grep -rn "PostReadSlot\\|QueryDebugState" windows/YumeDiskSCSI windows/AppKernel` 无源码命中。

**W3B**

- `msbuild windows\Layer2SlotProbe\Layer2SlotProbe.vcxproj /t:Rebuild /p:Configuration=Release /p:Platform=x64`
- `msbuild windows\Layer3AppKernelProbe\Layer3AppKernelProbe.vcxproj /t:Rebuild /p:Configuration=Release /p:Platform=x64`
- 静态检查：`grep -rn "QueryDebugState\\|PostReadSlot\\|ReadAck\\|WriteAck(" windows/Layer2SlotProbe` 无命中；`grep -rn "AkReportStagingAdopted" windows/Layer3AppKernelProbe` 有命中；`grep -rn "YUMEDISK_READ_BATCH\\|YUMEDISK_WRITE_BATCH" windows/Layer2SlotProbe` 有命中。
- 实机运行放到 W11（Layer2 短跑、Layer3 弹出用例），本包只保证构建和静态行为。

**W4**

- `cd cache && cargo test`
- 用例：自然 TTL 到期后 worker 调用 drain；诊断快照字段值与锁竞争；flush 失败重试期间 `is_busy` 为真；同一块 resident dirty + resident temp 并存时 `dirty_block_count == 1`。

**W5**

- `cd server && go build ./... && go test ./...`
- 用例：pause drain 期间的 ack 顺序与超时回滚；compact 版本不匹配在两个方向都返回 `StatusCompressionVersionMismatch`；同一连接只在一个索引里出现。

**W6**

- `cd compact/rust && cargo test`；`cd compact/go && go test ./...`
- `cd imgfmt && cmake -S . -B build-test && cmake --build build-test`；`cd mkfs && cmake -S . -B build-test && cmake --build build-test`
- 冒烟：`mkfs --fs ntfs --new 64 --image-format raw` 生成镜像并用现有工具打开；`--fs ntfs --sector-size 1024` 必须在建文件前报错；`--new` 超上限必须报错。

**W7**

- `cd server && go build ./... && go test ./...`
- 用例：现有 `sessionio` 测试全量通过；pause 与 renegotiate 路径不因包移动改变错误码。

**W8**

- `cd windows/host-media && cargo test`
- `cd windows/rust-cli && cargo test`
- `cd windows/tauri-client/src-tauri && cargo test`
- 静态检查：`windows/rust-cli/src` 与 `tauri/src-tauri/src` 不再存在第二份 `impl Media`。

**W9**

- 文档检查：`grep -rn "QUERY_DEBUG_STATE\\|last_write_activity_ms\\|保持 2 秒\\|0.1.2.0\\|alpha6.0" docs windows/BackendRust/BackendRust-SDK文档.md` 无命中。
- 链接检查：被引用的 `docs/tmp/*` 文件必须存在；不存在的引用删除。

**W10 构建与测试门**

按顺序执行：`server` → `cache` → `compact` → `imgfmt` → `mkfs` → `network-core` → `BackendRust` → `rust-cli` → `host-media` → `tauri-client` → 两个驱动 `.sln` → `Layer2SlotProbe` → `Layer3AppKernelProbe`。任一失败停止，记录工作包归属后回退。

**W11 VM 联调（独占）**

1. 用 `windows/setup/build.ps1` 出包，`vm_win11-admin` 安装驱动，重启后确认设备正常。
2. 网络盘 + cache 开，写 1 GB 过程中从资源管理器“弹出”：预期驱动收到 `START STOP UNIT`，接管记录，弹出成功，应用进“同步中”并在排空后回未挂载。
3. 同一场景用 fault proxy 丢弃写响应：预期接管失败，弹出失败，设备保留，应用状态不变。
4. 本地文件盘带 pending 写调用弹出命令：预期返回 `disk-cache-busy`，不丢 staging。
5. 只读网络盘系统弹出：预期成功，不出现接管失败。
6. `MODE SELECT(10)` 发 WCE=1：预期 `ILLEGAL REQUEST`。
7. 并发 `AdoptRequest` 与 `TargetRemoved`（代理延迟事件 slot）：预期接管仍能拿到 ack，事件不互相覆盖。
8. `Layer2SlotProbe` 短跑 60 秒：读写在批量协议下完成，控制台计数持续增长，Ctrl+C 后临时盘被清理。
9. `Layer3AppKernelProbe` 挂载后从系统弹出：预期探针收到 `AdoptRequest` 并回 ack，弹出成功。
10. 每条用例记录：时间、盘、cache 状态、事件顺序、`adopt=...` 日志、最终状态。

## 6. 开发原则

本轮逐条遵循 [`docs/development/development-principles.md`](../development/development-principles.md)，每条只写落到本轮的具体约束：

- **1. 极简核心**：只修审计列出的问题，不顺带加能力；错误出口用现有 `Option`/`Result`，不新增状态机；删除单槽写、旧回退路径，不保留“以后可能有用”的入口；W8 抽共享适配层只收两处已有代码，不设计插件点。
- **2. 激进更新**：`last_write_activity_ms`、`connection_aliases.go`、`right_io.rs`、单槽写路径、`tools/io-pending-lab` 直接删除，不保留兼容别名；`Layer2SlotProbe` 与 `Layer3AppKernelProbe` 不删除，按当前唯一协议改写后替换旧调用；`rust-cli` 与 `tauri-client` 的旧 `NetworkMedia` 在 W8 一次性替换，不双轨并存。
- **3. 单一来源**：连接索引、通知运行时、session 错误映射、注册状态、busy 判定、诊断脏块计数、`NetworkMedia`、`RAW` media 各只保留一个实现；接管后的 `pending_write_fragments` 以 staging 实际内容为准。
- **4. 边界检查**：形状校验只留在 `ClassifyFrame`；弹出 busy 检查上移到 `eject_disk` 分发点；SCSI 参数头的解析按 opcode 分开；`mkfs` 的格式约束在 CLI 入口检查一次。
- **5. 结构重构与层次依赖**：W4/W7/W8 的目录拆分按“最小组件目录”执行，拆分后统一入口、改完所有引用、删除旧文件；W6 拆 C 大文件时不改格式字段；不允许用别名转发层过渡。
- **6. 删除优先**：每个工作包先删旧实现再补新实现；无调用方的公开 API、只写不读字段、重复头文件声明一并删除；旧探针命令（`QUERY_DEBUG_STATE`、`POST_READ_SLOT`、单槽 ack）删除，探针本身按当前批量协议重写，不保留旧命令分支；删除清单以审计证据为准，不做“保留观察”。
- **7. 测试覆盖**：行为修复必须同时补成功、失败、超时、并发四类输入中的相关部分；W1/W2/W3 的接管路径、W5 的 pause 排空、W4 的 TTL 与诊断值必须有自动化测试；驱动没有单测的部分由 W11 的实机用例承担。
- **8. 文档跟随实现**：W9 只写最终状态；版本号、命令表、弹出与接管语义、worker 数、状态归属全部以代码为准；删除旧说法，不写“曾经如何”。
- **9. 语言风格**：新增注释和日志写执行者、动作、对象和结果；不写“落地”“在飞”“换挡”等比喻词；事件名、状态名、SCSI 命令名保留英文；按 [`docs/rules/documentation-rules.md`](../rules/documentation-rules.md) 的用词对照表检查。

本轮附加约束（不属于仓库开发原则）：

- 不修改协议 wire format；`AdoptStagingAck` 与 `AdoptRequest` 的字段和命令号保持不变。
- 子代理只做分配给自己的工作包，不执行 `git`，不使用 VM。
- 驱动、宿主与两个探针的行为联调统一放到 W11，不在单个工作包里单独装驱动验证。
- 保留项（格式枚举、UI 文案、`mkfs`/`imgfmt` 测试、`docs/tmp` 现有内容）不因顺手而改动。
