# `windows/tauri-client` Rust 侧重构拆解任务说明

## 0. 背景

当前 `windows/tauri-client` 的 Rust 侧网络盘与宿主桥接主线已经形成了基本闭环，但有几处文件已经达到“单文件职责开始堆叠、局部修改成本上升、测试和正式代码都不易继续扩展”的阶段。

本轮任务不是简单把大文件拆成多个小文件，也不是为了“看起来更整齐”而移动目录；本轮任务的目标是按当前项目文档口径，把已经成形的职责边界进一步收紧，把真实的底层能力、中层协作、上层编排拆开，并保留清晰、唯一的对外入口。

本次需要重点关注的文件有：

- `windows/tauri-client/src-tauri/src/network/draft_flow.rs`
- `windows/tauri-client/src-tauri/src/network/runtime_flow/rescan.rs`
- `windows/tauri-client/src-tauri/src/backend/network_media.rs`
- `windows/tauri-client/src-tauri/src/commands/disk.rs`

其中前三个已经接近或超过 `1000` 行；`commands/disk.rs` 虽然没有到 `1000` 行，但也已经接近“桥接层开始过厚”的边界，需要一并纳入评估。

## 1. 任务目标

本轮任务目标分成两层：

### 1.1 结构目标

- 将超大模块按真实职责拆成多层结构。
- 让目录层级本身表达边界，而不是继续依赖单文件堆叠或文件名前缀模拟分组。
- 为每个子模块保留单一职责和清晰入口。
- 删除不必要的旧桥接、重复判断和职责缠绕点。

### 1.2 维护目标

- 降低后续继续修改网络盘主线时的阅读和回归成本。
- 让测试可以跟随子模块稳定下沉，不再和生产代码长期混在同一大文件中。
- 让 `commands` 保持薄桥接，让 `workflow` 保持编排，让 `backend` 保持原生适配，让 `network` 保持网络域主线。

## 2. 本任务的正式依据

本轮判断和拆分必须服从以下正式文档口径：

- `docs/development/development-principles.md`
- `windows/tauri-client/AGENTS.md`
- `docs/network/client/tauri-client.md`

### 2.1 需要重点遵守的开发原则

#### 极简核心原则

- 先收最小核心闭环，不为未来假设提前抽象。
- 若当前只需要一种实现，就不要人为做多套并存结构。

#### 单一真实来源原则

- 一个状态只能有一个最终归属。
- 一个行为只能有一个最终决策点。
- 不要把同一个判断散落到多个层级重复兜底。

#### 边界闸口原则

- 输入校验、协议约束、重复校验应集中在唯一边界入口处理。
- 核心流内部尽量只处理已经成立的数据。

#### 结构重构与层次依赖原则

- 接近或超过 `1000` 行、职责混杂、同类逻辑散落时，应主动触发重构。
- 重构目标不是搬文件、换名字、加一层壳。
- 默认优先形成多层结构，至少区分：
  - 底层最小能力
  - 中层协作与适配
  - 上层业务编排与对外接口
- 稳定前缀一旦形成语义边界，应优先收成目录，而不是继续平铺 `xxx_a`、`xxx_b`。

#### 删除优先原则

- 如果旧入口、旧分支、旧桥接已经失去必要性，应直接删除。
- 不要为了过渡方便把旧结构长期保留在新结构外面。

### 2.2 `tauri-client` 本地约束

`windows/tauri-client/AGENTS.md` 已经明确：

- `src-tauri/src/commands`
  - 应该按能力拆分 command，保持薄桥接。
- `src-tauri/src/workflow`
  - 应承接上层编排和跨 flow 串接。
- `src-tauri/src/backend`
  - 应承接 Rust 侧对原生 backend / DLL / FFI 的适配封装。
- `src-tauri/src/state`
  - 应承接 Rust 侧运行态真状态持有。
- `src-tauri`
  - 不应把本应属于前端或 workflow 的流程编排长期堆在桥接层。

## 3. 当前现状

### 3.1 当前项目状态

- `windows/tauri-client` 当前工作树干净，没有未提交的本地改动。
- 网络盘主线已有比较清晰的正式口径，见 `docs/network/client/tauri-client.md`。
- `network` 相关目录已经出现部分结构化信号：
  - `state/network_client/` 已拆出 `connection_pool`、`drafts`、`opened_sessions`、`pending_events`
  - `network/runtime_flow/` 已单独收出 `rescan.rs`
  - `workflow/` 已存在 `network_runtime.rs`、`network_draft.rs`、`runtime_disk.rs`

这说明项目整体方向已经在往“分层、目录化、真状态收口”的方向推进；当前问题主要集中在少数文件还保留单文件堆叠状态。

### 3.2 目标文件体量现状

按当前仓库扫描结果：

| 文件 | 总行数 | 生产代码 | 测试代码 | 初步判断 |
| --- | ---: | ---: | ---: | --- |
| `network/draft_flow.rs` | 974 | 332 | 642 | 生产代码不算极长，但职责混合明显，且测试已严重挤占单文件空间 |
| `network/runtime_flow/rescan.rs` | 1200 | 522 | 678 | 最明显的重构目标，已天然形成多段流水 |
| `backend/network_media.rs` | 981 | 544 | 437 | 适配器、cache 右侧 I/O、错误映射、失效派发混在一起 |
| `commands/disk.rs` | 718 | 718 | 0 | 还不是最大文件，但 command 桥接已开始过厚 |

这里要特别注意：

- 不能只看总行数机械判断。
- `draft_flow.rs` 和 `rescan.rs` 的问题，一半来自职责混合，一半来自测试和生产代码长期混在同一文件。
- `commands/disk.rs` 的问题不在于“已经 1000 行”，而在于它作为 `commands` 层，已经开始承担过多 DTO、映射、状态回滚和流程分支。

### 3.3 当前调用关系概览

当前主线大致是：

```text
commands/*
  -> workflow/*
    -> network/* 或 backend/*
      -> state/* / backend_rust / network_core
```

网络盘相关当前固定链路为：

```text
commands/network_disk.rs
  -> workflow/network_draft.rs
    -> network/draft_flow.rs

commands/disk.rs
  -> workflow/runtime_disk.rs
    -> network/runtime_flow/*
    -> backend/disk_service.rs

lib.rs 后台 watcher
  -> workflow/network_runtime.rs
    -> network/event_reconciler.rs
```

这条链路说明：

- `workflow` 已经是正式的上层编排层。
- `network` 更适合承接网络域的核心流和收束逻辑。
- `commands` 应继续收薄，而不是继续吸入业务判断。

## 4. 各目标文件的具体现状判断

### 4.1 `network/draft_flow.rs`

当前文件实际同时承担了以下职责：

- draft 请求类型定义
- draft 快照映射
- 测试连接
- 创建 draft
- 添加 draft item
- draft 内部唯一性检查
- `authenticate -> open -> describe` 网络引导
- 提交时写入 `DiskRuntime`
- 提交时接管 live `opened_session`
- dispose 时关闭临时 session、回收 connection
- 对应错误码映射

当前生产代码虽然只有约 `332` 行，但职责已经明显混在一起。它既像“网络盘 draft 的 API 文件”，又像“网络盘 draft 的 service 文件”，还同时承担了“网络 bootstrap”和“提交持久化”的部分编排。

当前主要问题：

- draft 入口、network bootstrap、submit 持久化接管、dispose cleanup 混在同一文件。
- `authenticate / open / describe` 这类子流程没有形成独立最小能力块。
- 测试与生产代码混在一起，导致文件肉眼体量接近 `1000` 行。

当前有利条件：

- `gateway_ops.rs`、`validation.rs`、`uniqueness.rs` 已存在，可作为进一步拆分的底层依托。
- `workflow/network_draft.rs` 已是外层编排入口，说明 `draft_flow` 可以继续向更细颗粒度拆分，而不必保留“大一统文件”。

### 4.2 `network/runtime_flow/rescan.rs`

当前文件已经天然长成一条四段流水中的三层实现：

- `collect_network_rescan_plans`
- `resolve_network_rescan_plan`
- `commit_network_rescan_resolution`

文件内部又进一步包含：

- task 收集
- 按 `server_addr` 分组
- 观测收集
- 单任务 candidate / failure 判定
- backend 冲突裁决
- session cleanup 决策
- state 写回和 runtime 状态更新
- 辅助排序函数
- 大量对应用例测试

这是当前最适合优先重构的文件，原因如下：

- 目标分层已经自然存在，不需要重新发明抽象。
- `runtime_flow/mod.rs` 已经把它按 `collect / resolve / commit` 三个子口向外暴露。
- 当前文件不是“是否应该拆”的问题，而是“已经具备目录化拆分条件但还没落目录”。

当前主要问题：

- 单文件中同时存在 plan、resolution、commit 三层逻辑。
- 观测阶段和裁决阶段的内部类型都堆在一起，后续扩展冲突策略会继续放大复杂度。
- 测试与正式代码混排，阅读门槛高。

当前最强的重构信号：

- `collect_network_rescan_plans` / `resolve_network_rescan_plan` / `commit_network_rescan_resolution` 已经是稳定子组件边界。
- 这正符合开发原则中“稳定前缀 / 稳定语义边界优先收目录”的要求。

### 4.3 `backend/network_media.rs`

当前文件内部同时承接了：

- `NetworkMedia` 宿主介质外观
- `MediaPath` 只读旁路 / `rw + cache` 双路径选择
- `DiskSessionAtIo` 作为 cache 右侧 I/O 适配器
- cache 配置常量
- temp 目录准备
- offset / range / logical tail 对齐规则
- chunked `read_at / write_at`
- 网络错误到 cache / backend 错误的双向映射
- terminal error invalidation 派发
- 大量行为测试

这个文件当前已经不是“单纯的 backend 适配器文件”，而是同时装下了：

- 宿主 media 外壳
- cache 右侧 I/O 实现
- 错误适配规则
- 文件系统临时目录策略
- 终态失效通知机制

当前主要问题：

- 只读旁路和缓存写路径都在一个文件里描述。
- `DiskSessionAtIo` 已经是一块独立语义很强的子组件，但还没有单独成模块。
- 错误映射和 tail block 规则是底层细节，不应该长期夹在外层 `NetworkMedia` 主体实现中。

当前重构方向很明确：

- `NetworkMedia` 本身保留为对外入口。
- 右侧 cache I/O、range 规则、错误映射、invalidation 派发都可以下沉。

### 4.4 `commands/disk.rs`

这个文件当前虽然只有 `718` 行，但已经不是“纯薄桥接”。

当前内部包含：

- 大量 request / response DTO
- 多类 UI 展示 DTO
- `disk_service` 到 command DTO 的映射
- 查询类 command
- 创建类 command
- 挂载 / 拔出 command
- 删除 / 撤销删除 / commit 删除 command
- 更新 command
- 一部分持久化失败回滚
- 对 runtime rescan 状态的分支判断

这个文件的特殊点在于：

- 它的复杂度主要不来自底层算法，而来自“桥接类型 + 桥接动作 + 回滚分支”都堆在一个 command 文件里。
- 因为它位于 `commands` 层，所以判断标准不能只看行数；更应看它是否还符合“薄桥接”的定位。

当前判断：

- 这个文件应纳入重构范围。
- 但优先级应低于 `rescan.rs`、`draft_flow.rs`、`network_media.rs`。
- 它后续的拆分重点是“让 command 更薄”，而不是单纯拆一堆 DTO 文件了事。

## 5. 任务要求

## 5.1 总体要求

- 本轮重构必须按职责拆，不按行数硬拆。
- 新结构必须形成多层，而不是简单搬出一个 `helper.rs` 就结束。
- 必须保留清晰、唯一的对外入口。
- 旧入口如果已经失去必要性，应及时删除，不保留长期兼容壳。

## 5.2 对目录组织的要求

- 稳定语义边界优先收目录。
- 对于 `network/runtime_flow/rescan.rs` 这类已经明显形成子组件边界的文件，优先改为目录：
  - 例如 `network/runtime_flow/rescan/mod.rs`
  - 再配套 `plan.rs`、`resolve.rs`、`commit.rs`、`tests.rs`
- 对于 `backend/network_media.rs` 这类“一个对外入口 + 多块内部实现”的文件，优先改为目录：
  - 例如 `backend/network_media/mod.rs`
  - 再配套若干内部子模块

## 5.3 对依赖和职责的要求

- `commands`
  - 保持 command DTO 和薄桥接职责，不继续吸入编排逻辑。
- `workflow`
  - 保持跨模块编排和串接职责。
- `network`
  - 保持网络域主线逻辑、唯一性、cleanup、event 收束、rescan 裁决等职责。
- `backend`
  - 保持对 `BackendRust` / `Media` / `cache` / 本地文件等原生适配职责。
- `state`
  - 保持真状态归属，不让 state 再分叉到别处。

## 5.4 对测试的要求

- 测试必须跟随模块拆分一起下沉。
- 不要为了“先拆代码”把原有测试暂时留在旧大文件里长期不动。
- 对涉及状态收束、session cleanup、backend conflict、tail block、drop flush 的模块，拆分后仍需保持原测试窗口覆盖。

## 5.5 对行为边界的要求

本轮重构是结构收束，不是行为重写。除非确有必要，不应主动改变以下正式口径：

- draft 提交后先持久化 `DiskRuntime`，再接管 live `opened_session`
- 网络盘重扫仍按当前 plan -> resolve -> commit 主线执行
- 同 `(server_addr, remote_backend_id)` 冲突时只保留一个 `ro`
- 挂载时才创建 `NetworkMedia`
- 删除网络盘时关闭 live `disksession`
- `NetworkMedia` 的 `rw` 路径继续通过 cache 适配

## 6. 推荐的拆分方向

以下是当前最贴近现有代码实际、同时符合项目约束的推荐方案。

### 6.1 `network/runtime_flow/rescan.rs`

推荐优先级：最高。

推荐目录形态：

```text
network/runtime_flow/rescan/
  mod.rs
  types.rs
  plan.rs
  observe.rs
  resolve.rs
  commit.rs
  tests.rs
```

建议职责划分：

- `mod.rs`
  - 对外唯一入口
  - 暴露 `rescan_network_runtimes`
  - 暴露当前已有的三段公开子口
- `types.rs`
  - `NetworkRescanTask`
  - `NetworkRescanServerPlan`
  - `NetworkRescanServerResolution`
  - candidate / failure / action / commit result 等内部结构
- `plan.rs`
  - task 收集
  - 按 server 分组
- `observe.rs`
  - live session 复用判定
  - `connect -> auth -> open -> describe` 获取 candidate
  - stale session 识别
- `resolve.rs`
  - backend conflict 裁决
  - winner / loser 规则
  - action 构建
- `commit.rs`
  - session close / insert
  - runtime 状态写回
  - connection cleanup 收口
- `tests.rs`
  - 将当前大部分测试搬出正式代码文件

注意点：

- 对外公开的函数名尽量保持不变，减少调用点改动。
- 先按现有自然分层拆，不要额外发明新的 service 层。

### 6.2 `network/draft_flow.rs`

推荐优先级：第二。

推荐目录形态：

```text
network/draft_flow/
  mod.rs
  types.rs
  connect.rs
  add.rs
  submit.rs
  dispose.rs
  snapshot.rs
  errors.rs
  tests.rs
```

建议职责划分：

- `mod.rs`
  - 对外保留 `test_connection`
  - `create_network_draft`
  - `add_network_draft_item`
  - `remove_network_draft_item`
  - `submit_network_draft`
  - `dispose_network_draft`
- `types.rs`
  - request / snapshot 类型定义
- `snapshot.rs`
  - draft -> snapshot 映射
- `errors.rs`
  - `map_connect_error`
  - `map_auth_error`
  - `map_open_error`
  - `map_metadata_error`
- `connect.rs`
  - 测试连接
  - 创建空 draft
- `add.rs`
  - 添加 draft item
  - 唯一性检查
  - 打开 session / describe / draft 写入
- `submit.rs`
  - 防御性重复检查
  - 正式 `DiskRuntime` 写入
  - 持久化失败回滚
  - 接管 live `opened_session`
- `dispose.rs`
  - 删除单项和整体 draft cleanup

注意点：

- 不要把当前已有的 `gateway_ops`、`validation`、`uniqueness` 再重复包装成新的兼容层。
- 能直接复用已有底层能力时，优先直接调用。

### 6.3 `backend/network_media.rs`

推荐优先级：第三。

推荐目录形态：

```text
backend/network_media/
  mod.rs
  invalidation.rs
  cache_config.rs
  session_io.rs
  disk_session_at_io.rs
  errors.rs
  tests.rs
```

建议职责划分：

- `mod.rs`
  - `NetworkMedia` 对外唯一入口
  - 只保留外观、路径选择、`Media` trait 实现主线
- `invalidation.rs`
  - `InvalidationDispatch`
  - terminal error 判定与 handler 触发
- `cache_config.rs`
  - cache 常量
  - temp dir 准备
  - 路径 sanitize
- `session_io.rs`
  - chunked `read_session_bytes`
  - chunked `write_session_bytes`
  - cache 右侧读写辅助
  - tail block 可见长度逻辑
- `disk_session_at_io.rs`
  - `DiskSessionAtIo`
  - `AtIo` 实现
  - 对齐与逻辑尾块规则
- `errors.rs`
  - network -> cache
  - cache -> backend
  - network -> backend
- `tests.rs`
  - 行为测试整体迁出

注意点：

- `NetworkMedia` 作为对外入口应继续稳定存在。
- 不要把它拆得过细到“每个小函数一个文件”的程度。
- 重点是把“宿主介质外观”和“cache 右侧 I/O 实现细节”分开。

### 6.4 `commands/disk.rs`

推荐优先级：第四。

推荐目录形态：

```text
commands/disk/
  mod.rs
  dto.rs
  mapper.rs
  query.rs
  create.rs
  runtime.rs
  deletion.rs
  update.rs
```

建议职责划分：

- `mod.rs`
  - 聚合 re-export
  - 保持 Tauri command 暴露口稳定
- `dto.rs`
  - request / response DTO
- `mapper.rs`
  - snapshot -> DTO
  - enum 映射
- `query.rs`
  - `query_managed_disks`
  - `query_home_disk_list`
  - `query_runtime_rescan_state`
- `create.rs`
  - `create_memory_disk`
  - `create_file_disk`
  - `create_new_file_disk`
  - 文件选择入口
- `runtime.rs`
  - `rescan_runtime_disks`
  - `mount_disk`
  - `eject_disk`
- `deletion.rs`
  - `delete_disk`
  - `undo_delete_disk`
  - `commit_deleted_disk`
- `update.rs`
  - `update_disk`

注意点：

- 这里的关键不是只拆 DTO。
- 如果拆完后 `query/create/deletion/update` 仍然塞了大量回滚和跨模块编排，应继续考虑把部分编排下沉到 `workflow/runtime_disk.rs` 或相邻 workflow。
- 不能让 `commands/disk` 拆完目录以后，实质上仍然只是“一个大文件换成八个平铺壳”。

## 7. 建议执行顺序

推荐按以下顺序推进：

1. `network/runtime_flow/rescan.rs`
2. `network/draft_flow.rs`
3. `backend/network_media.rs`
4. `commands/disk.rs`

这个顺序的原因：

- `rescan.rs` 已经天然形成稳定分层，最容易先拿下。
- `draft_flow.rs` 依赖的底层组件已经存在，适合在 `rescan` 之后继续按相同方式收口。
- `network_media.rs` 更偏底层适配，拆分时需要同时留意 `cache` 和 `BackendRust` 交互，不建议作为第一刀。
- `commands/disk.rs` 更像桥接收薄动作，放在前三个收口之后再做，判断会更准确。

## 8. 工作步骤

### 8.1 第一步：锁定对外入口与调用点

- 列出每个目标文件当前暴露的 `pub fn`、`pub struct`、`pub enum`。
- 列出它们分别被谁调用：
  - `commands`
  - `workflow`
  - `lib.rs`
  - 同层 `mod.rs`
- 先确认哪些对外口必须稳定保留，哪些只是内部细节。

输出要求：

- 形成“保留入口”和“内部可下沉实现”的清单。

### 8.2 第二步：先拆测试与生产代码

对前三个文件，先把内联测试整体迁出到同目录下的 `tests.rs` 或等价测试模块中。

原因：

- 这一步能立刻降低正式代码文件体积。
- 能先把“结构问题”和“测试体量问题”分离开。
- 拆测试时顺带能看清正式运行时代码真正的职责分界。

注意：

- 迁测试时不要改变测试覆盖窗口。
- 迁完后先保证 `cargo test` 可通过。

### 8.3 第三步：按现有自然边界拆分正式代码

对每个文件，优先按当前已经存在的自然边界拆，不凭空设计新抽象。

例如：

- `rescan` 直接按 `plan / resolve / commit`
- `draft_flow` 直接按 `connect / add / submit / dispose`
- `network_media` 直接按 `outer media / right io / invalidation / error mapping`

注意：

- 拆分过程中要优先把稳定底层实现下沉。
- 上层 `mod.rs` 负责维持唯一对外入口和编排，不要让它再次长回一个新大文件。

### 8.4 第四步：删除失效旧结构

当新目录结构已经承接完职责后：

- 删除旧单文件中的重复实现
- 删除临时桥接
- 删除只为过渡存在的 re-export 噪音

禁止事项：

- 保留旧文件继续转调新实现，长期形成“新旧双轨壳”。
- 为了减少一时改动而让旧入口长期存在。

### 8.5 第五步：调整引用并统一收口

- 更新 `mod.rs`
- 更新 `use` 路径
- 更新 `workflow`、`commands`、`lib.rs` 的引用
- 保证每个能力仍然只有一个正式入口

目标：

- 外层调用者尽量不感知内部结构膨胀。
- 内部结构层次明确，但外部调用口仍然稳定。

### 8.6 第六步：回归测试和文档同步

至少需要覆盖：

- `cargo test --manifest-path windows/tauri-client/src-tauri/Cargo.toml`

必要时补充检查：

- 是否有与 `network-core` 交互边界相关的测试需要重新跑
- 是否有 docs 中需要同步更新的结构说明

文档同步重点：

- 若目录结构变化显著，应同步更新 `docs/network/client/tauri-client.md`
- 至少更新当前正式代码落点部分

## 9. 验收标准

完成本轮重构后，应满足以下验收标准：

### 9.1 结构验收

- 目标大文件已被拆成目录化多层结构，或至少已明显拆成稳定子模块。
- `commands` / `workflow` / `network` / `backend` 的职责边界比当前更清晰。
- 不再依赖单一超大文件承接多个层次职责。

### 9.2 代码验收

- 对外公开行为不变，除非有明确设计调整。
- 旧过渡壳已删除，不保留长期双轨。
- 模块名、目录名、导出方式清晰，不制造新的命名噪音。

### 9.3 测试验收

- 现有相关测试全部可通过。
- 拆分后测试仍覆盖关键风险窗口：
  - backend conflict
  - stale session cleanup
  - mounted/unmounted 状态收束
  - tail block 读写
  - media invalidation
  - 删除 / 撤销删除 / 持久化回滚

### 9.4 文档验收

- 若结构发生明显变化，正式文档中的代码落点描述已同步。
- `docs` 不再引用已删除或已过时的旧结构。

## 10. 当前阶段结论

基于当前代码和文档口径，可以明确得出以下结论：

- 这不是一次“文件整理”任务，而是一次正式的结构重构任务。
- `network/runtime_flow/rescan.rs` 是最优先、最明确、最容易形成标准拆分范式的目标。
- `network/draft_flow.rs` 和 `backend/network_media.rs` 都已经达到“继续堆在单文件里会增加维护成本”的阶段。
- `commands/disk.rs` 虽未达到 `1000` 行，但已经偏离“薄桥接”目标，应在前三个核心模块收口后继续拆薄。
- 本轮重构应优先复用当前项目已经形成的拆分方向，而不是重新发明一套抽象体系。

## 11. 后续执行建议

建议实际落地时采用“一次只重构一个组件”的方式推进：

1. 先完成 `rescan`
2. 跑测试
3. 再完成 `draft_flow`
4. 跑测试
5. 再完成 `network_media`
6. 跑测试
7. 最后收薄 `commands/disk`

这样做的好处：

- 每一步回归面更可控
- 更容易定位结构调整引入的问题
- 也更符合当前项目“最小闭环逐步收束”的开发原则

本文件当前只负责沉淀任务说明和执行口径，不代表重构已开始实施。
