# `windows/tauri-client` Rust 侧剩余重构任务说明

## 0. 背景

`windows/tauri-client` Rust 侧这一轮结构收口，原先一共锁定了四个重点文件：

- `windows/tauri-client/src-tauri/src/network/draft_flow.rs`
- `windows/tauri-client/src-tauri/src/network/runtime_flow/rescan.rs`
- `windows/tauri-client/src-tauri/src/backend/network_media.rs`
- `windows/tauri-client/src-tauri/src/commands/disk.rs`

其中两项已经完成：

- `commands/disk.rs` 已目录化拆成 `commands/disk/`
- `network/runtime_flow/rescan.rs` 已目录化拆成 `network/runtime_flow/rescan/`

因此，本文件现在只保留“剩余待做项”的正式口径，不再把已经完成的两个模块继续列为当前待办。

当前剩余目标只包括：

- `windows/tauri-client/src-tauri/src/network/draft_flow.rs`
- `windows/tauri-client/src-tauri/src/backend/network_media.rs`

本文件的职责也相应收窄为：

- 说明这两个剩余模块为什么还需要重构
- 明确当前现状和拆分边界
- 约束后续重构时的工作方式
- 给出推荐的目录结构、执行步骤和验收口径

## 1. 当前任务范围

本文件当前只覆盖以下两个文件：

- `network/draft_flow.rs`
- `backend/network_media.rs`

当前明确不再纳入本轮剩余待办的内容：

- `commands/disk`
- `network/runtime_flow/rescan`

这两块已经完成目录化和测试回归，不再作为当前重构清单的一部分。

## 2. 已完成状态

为了避免后续误判范围，这里先固定当前已经完成的结构收口结果。

### 2.1 已完成模块

#### `commands/disk`

已从单文件：

```text
src-tauri/src/commands/disk.rs
```

收成目录：

```text
src-tauri/src/commands/disk/
  mod.rs
  dto.rs
  mapper.rs
  query.rs
  create.rs
  runtime.rs
  deletion.rs
  update.rs
```

当前口径：

- DTO 已从 command 主文件下沉
- 映射逻辑已独立
- query / create / deletion / update / runtime command 已拆开
- `mod.rs` 当前只负责聚合和 Tauri command 对外入口

#### `network/runtime_flow/rescan`

已从单文件：

```text
src-tauri/src/network/runtime_flow/rescan.rs
```

收成目录：

```text
src-tauri/src/network/runtime_flow/rescan/
  mod.rs
  types.rs
  plan.rs
  observe.rs
  resolve.rs
  commit.rs
  tests.rs
```

当前口径：

- `plan / observe / resolve / commit` 已按自然流水拆开
- 类型定义已集中
- 测试已从正式代码主体中迁出
- 原有公开入口仍保留在 `mod.rs`

### 2.2 当前剩余问题的性质

现在剩下的两个文件，不再是“桥接层过厚”和“天然四段流水未目录化”的问题，而是另外两类结构问题：

- `draft_flow.rs`
  - 属于网络盘 draft 生命周期和提交主线的职责混杂
- `network_media.rs`
  - 属于 backend 适配器、cache 右侧 I/O 和错误映射混杂

也就是说，剩余待办的重点已经从“外层桥接收薄”转成：

- 继续把网络盘 draft 主线拆成更清晰的多层结构
- 继续把 network media 的底层细节下沉，恢复清晰边界

## 3. 本任务的正式依据

本轮剩余任务仍必须服从以下正式文档口径：

- `docs/development/development-principles.md`
- `windows/tauri-client/AGENTS.md`
- `docs/network/client/tauri-client.md`

### 3.1 本轮最关键的开发原则

#### 极简核心原则

- 先把最小核心闭环收清，再谈抽象和扩展
- 没有真实需要时，不新增多套模式或中间层

#### 单一真实来源原则

- 状态只能有一个最终持有者
- 行为只能有一个最终决策点
- 不允许同一判断在多个层级平行维护

#### 边界闸口原则

- 输入校验、唯一性约束、协议约束应集中在入口
- 核心流内部尽量只处理成立后的数据和流程

#### 结构重构与层次依赖原则

- 结构复杂度明显上升时，要主动重构
- 重构不是简单搬文件和换名字
- 至少区分：
  - 底层最小能力
  - 中层协作与适配
  - 上层业务编排与对外接口
- 稳定语义边界应收成目录，而不是继续平铺

#### 删除优先原则

- 旧入口、旧壳、旧中转一旦失去必要性，应直接删除
- 不为“过渡方便”长期保留双轨结构

### 3.2 `tauri-client` 本地结构约束

`windows/tauri-client/AGENTS.md` 已固定以下边界：

- `src-tauri/src/commands`
  - 薄桥接，不堆业务编排
- `src-tauri/src/workflow`
  - 承接上层编排和跨 flow 串接
- `src-tauri/src/network`
  - 承接网络域主线逻辑、网络状态收口、网络行为编排
- `src-tauri/src/backend`
  - 承接对 `BackendRust` / `Media` / FFI / 底层适配的封装
- `src-tauri/src/state`
  - 承接 Rust 侧真状态持有

这意味着：

- `draft_flow` 的拆分应继续留在 `network/` 语义下
- `network_media` 的拆分应继续留在 `backend/` 语义下
- 不应把这两块内容拆到无关层级去“凑目录”

## 4. 当前现状

### 4.1 当前项目状态

截至本文件更新时：

- `windows/tauri-client` 本轮已完成 `disk` 和 `rescan` 的重构提交
- 当前剩余待办只剩 `draft_flow` 和 `network_media`
- 网络盘正式边界仍以 `docs/network/client/tauri-client.md` 为准

当前项目在结构上已经具备一些稳定信号：

- `state/network_client/`
  - 已拆出 `connection_pool`、`drafts`、`opened_sessions`、`pending_events`
- `network/runtime_flow/rescan/`
  - 已完成目录化拆分
- `commands/disk/`
  - 已完成目录化拆分

这说明当前项目的整体重构方向已经明确，不需要再重新发明一套模块组织方式。剩余两项应沿同一风格继续推进。

### 4.2 剩余目标文件体量现状

当前剩余目标文件如下：

| 文件 | 总行数 | 生产代码 | 测试代码 | 当前判断 |
| --- | ---: | ---: | ---: | --- |
| `network/draft_flow.rs` | 974 | 332 | 642 | 生产代码不算巨型，但职责混合明显，且测试体量过大 |
| `backend/network_media.rs` | 981 | 544 | 437 | 正式代码已经过厚，底层适配细节与外层 media 外壳混在一起 |

这里仍然要强调：

- 当前判断不能只靠总行数
- `draft_flow.rs` 的主要问题是职责混杂和测试堆叠
- `network_media.rs` 的主要问题是底层实现细节没有充分下沉

## 5. 剩余两个文件的具体现状判断

## 5.1 `network/draft_flow.rs`

### 当前承载的职责

当前 `draft_flow.rs` 实际同时承担了以下内容：

- draft 请求类型定义
- draft 快照类型定义
- draft 快照映射
- 测试连接
- 创建 draft
- 添加 draft item
- draft 添加时的唯一性检查
- `authenticate -> open -> describe` 网络引导
- 提交时写入 `DiskRuntime`
- 提交时接管 live `opened_session`
- draft dispose cleanup
- 多类错误到 `ApiError` 的映射
- 与上述流程对应的大量测试

### 当前结构问题

这个文件的核心问题不在于“生产代码已经 1000 行”，而在于：

- draft 入口、network bootstrap、submit 持久化接管、dispose cleanup 全部混在一个文件
- request / snapshot 类型和正式业务实现没有拆层
- `authenticate / open / describe` 这类稳定子流程还没有形成独立承载点
- 测试和正式代码混在一起，导致文件阅读负担明显变大

### 当前有利条件

这个文件并不是从零开始拆，当前已经有不错的底层条件：

- `network/gateway_ops.rs`
  - 已承接 connect / auth / open / describe 最小网络操作
- `network/validation.rs`
  - 已承接边界输入校验
- `network/uniqueness.rs`
  - 已承接重复约束检查
- `workflow/network_draft.rs`
  - 已是上层 draft 编排入口

这说明：

- `draft_flow.rs` 当前不需要再发明一个“大而全 service 层”
- 更合适的做法是顺着现有底层能力，把 draft 自己的职责拆成更细的稳定子模块

### 当前正式边界不能被打乱的部分

在重构 `draft_flow` 时，以下行为口径默认不应改变：

- 测试连接仍是对现有 `server_addr` 的连接能力检查
- 添加 draft item 时仍走：
  - `authenticate`
  - `SessionOpen`
  - `SessionDescribe`
  - 唯一性检查
  - 写入 draft
- 提交时仍先持久化 `DiskRuntime`
- 持久化成功后再把 draft 持有的 live `disksession` 接管进 `opened_sessions`
- `dispose` 时仍关闭临时 session，并做 draft 级 connection cleanup

换句话说，本轮对 `draft_flow` 的目标是结构收口，不是 draft 行为改写。

## 5.2 `backend/network_media.rs`

### 当前承载的职责

当前 `network_media.rs` 同时承接了：

- `NetworkMedia` 作为宿主对外 `Media` 外观
- `MediaPath` 的只读旁路和 `rw + cache` 双路径
- `DiskSessionAtIo` 作为 cache 右侧 I/O 适配器
- cache 配置常量
- temp 目录准备和清理
- path sanitize
- range 校验
- 逻辑尾块长度对齐
- chunked `read_session_bytes`
- chunked `write_session_bytes`
- cache 右侧读写辅助
- `NetworkClientError -> CacheError`
- `CacheError -> BackendError`
- `NetworkClientError -> BackendError`
- terminal error invalidation 派发
- 大量行为测试

### 当前结构问题

这个文件的核心问题是：

- `NetworkMedia` 外壳和 cache 右侧 I/O 实现混在一起
- 只读旁路与缓存写路径共居一个文件，边界不够清晰
- `DiskSessionAtIo` 已经是一块独立语义很强的子组件，但仍然内嵌在主文件
- range / tail block / chunk split / error mapping 这些底层规则没有下沉
- 行为测试仍与正式代码长期混排

### 当前有利条件

这个文件也已经具备比较自然的拆分边界：

- `NetworkMedia`
  - 可以继续作为对外唯一入口
- `DiskSessionAtIo`
  - 可以单独下沉为右侧 I/O 子模块
- cache 配置与 temp dir
  - 可以独立下沉
- error mapping
  - 可以独立下沉
- invalidation dispatch
  - 可以独立下沉

也就是说，`network_media` 的问题并不是“边界还没长出来”，而是“边界已经存在，但还没有被目录化表达出来”。

### 当前正式边界不能被打乱的部分

在重构 `network_media` 时，以下行为边界默认不应改变：

- 挂载时仍通过 `NetworkMedia::bind(...)` 形成网络盘介质视图
- `configured_read_only || metadata.read_only` 仍决定最终只读属性
- 只读路径继续走 bypass，不使用写缓存
- `rw` 路径继续通过 cache 适配
- data plane 仍按 `MAX_DATA_PLANE_RAW_BYTES` 分片读写
- 逻辑尾块的可见前缀规则不改
- terminal network error 仍通过 invalidation handler 上报
- `Drop` 路径仍保持 cache flush / temp dir 清理口径

## 6. 剩余任务要求

## 6.1 总体要求

- 本轮剩余任务必须按职责拆，不按行数硬拆
- 新结构必须形成多层，而不是单纯搬出一堆 `helper.rs`
- 对外入口必须清晰唯一
- 临时桥接和失效旧结构在完成迁移后应删除

## 6.2 对测试的要求

- 测试必须跟随模块拆分一起迁出
- 不允许为了“先把正式代码拆开”而把大量测试继续长期留在旧单文件中
- 迁完后仍要保持当前关键风险窗口覆盖

## 6.3 对行为稳定性的要求

除非有额外明确需求，本轮默认不改业务行为：

- 不改变 draft 提交、接管、dispose 的正式顺序
- 不改变 network media 的只读 / 缓存 / invalidation / tail block 规则
- 不引入新的持久化字段
- 不引入新的 runtime 真状态副本

## 6.4 对目录组织的要求

- 如果已经形成稳定子边界，应优先收目录
- 不要继续在同层平铺大量 `xxx_foo.rs`
- `mod.rs` 应作为外层统一入口，而不是重新长成一个新巨型文件

## 7. 推荐拆分方向

## 7.1 `network/draft_flow.rs`

推荐目录形态：

```text
network/draft_flow/
  mod.rs
  types.rs
  snapshot.rs
  errors.rs
  connect.rs
  add.rs
  submit.rs
  dispose.rs
  tests.rs
```

建议职责划分：

- `mod.rs`
  - 对外唯一入口
  - 聚合并暴露：
    - `test_connection`
    - `create_network_draft`
    - `add_network_draft_item`
    - `remove_network_draft_item`
    - `submit_network_draft`
    - `dispose_network_draft`
- `types.rs`
  - request / snapshot 类型定义
- `snapshot.rs`
  - `NetworkCreateDraft -> Snapshot` 映射
- `errors.rs`
  - `NetworkClientError -> ApiError` 映射
- `connect.rs`
  - 测试连接
  - 创建空 draft
- `add.rs`
  - 添加 item
  - draft 层唯一性检查
  - `authenticate / open / describe`
  - 写入 draft
- `submit.rs`
  - 提交前防御性重复检查
  - `DiskRuntime` 写入
  - 持久化失败回滚
  - `opened_sessions` 接管
- `dispose.rs`
  - 删除单项
  - dispose 整个 draft
  - 临时 session cleanup
  - connection cleanup
- `tests.rs`
  - 将当前测试迁出正式代码主体

当前不推荐的错误做法：

- 额外再造一个 `draft_service.rs` 包一层现有逻辑
- 把 `gateway_ops` 再包成新的兼容壳
- 为了减少改动而把旧 `draft_flow.rs` 长期保留成转发入口

## 7.2 `backend/network_media.rs`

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
  - 只保留外观、路径选择和 `Media` trait 主线
- `invalidation.rs`
  - `InvalidationDispatch`
  - terminal error 判定与触发
- `cache_config.rs`
  - cache 常量
  - temp dir 准备
  - path sanitize
- `session_io.rs`
  - chunked session read/write
  - visible length 规则
  - cache 右侧 session I/O 辅助
- `disk_session_at_io.rs`
  - `DiskSessionAtIo`
  - `AtIo` 实现
  - 右侧块对齐和 logical tail 规则
- `errors.rs`
  - network / cache / backend 错误映射
- `tests.rs`
  - 行为测试整体迁出

当前不推荐的错误做法：

- 把每个小函数拆成独立文件，导致结构过碎
- 把 `NetworkMedia` 自己拆没了，对外入口分叉
- 把 cache 右侧 I/O 逻辑塞回 `shared` 或无语义的通用目录

## 8. 推荐执行顺序

当前只剩两个文件，推荐顺序如下：

1. `network/draft_flow.rs`
2. `backend/network_media.rs`

推荐这样排的原因：

- `draft_flow` 更靠近当前网络盘 draft 编排主线，拆分风险相对更可控
- `network_media` 更偏底层，涉及 cache、I/O 分片、tail block、drop flush，回归窗口更广
- 先收 `draft_flow`，能继续清理网络域上层结构
- 再收 `network_media`，可以集中验证底层行为不变

当然，如果后续实际改动中发现 `network_media` 有更强的局部需求，也可以调整顺序，但默认仍建议先做 `draft_flow`

## 9. 工作步骤

## 9.1 第一步：确认公开入口

对每个剩余目标文件先做一轮入口盘点：

- 列出 `pub fn`、`pub struct`、`pub enum`
- 确认哪些是当前外部调用点真实依赖的接口
- 确认哪些只是文件内部细节

目标：

- 先固定“必须稳定保留”的对外口
- 避免拆分时把内部细节误当成公开能力

## 9.2 第二步：先迁测试

对两个文件都优先做：

- 把内联测试迁到 `tests.rs` 或等价测试模块

这样做的原因：

- 先把测试体量从正式代码中剥离
- 更容易看清生产代码真正的职责边界
- 也更符合当前已经在 `rescan` 中采用的结构方式

## 9.3 第三步：按自然边界拆生产代码

### 对 `draft_flow`

先沿现有自然边界拆：

- 类型
- 快照映射
- 错误映射
- connect
- add
- submit
- dispose

### 对 `network_media`

先沿现有自然边界拆：

- 外层 media 入口
- invalidation
- cache 配置
- session I/O
- 右侧 `DiskSessionAtIo`
- 错误映射

重点要求：

- 优先抽出稳定、通用、低语义的底层能力
- 让上层 `mod.rs` 只负责收束，不再重新膨胀

## 9.4 第四步：删除旧结构

当新结构已经稳定承接职责后：

- 删除旧单文件
- 删除过渡 re-export 噪音
- 删除为了迁移临时存在的壳层

固定禁止：

- 旧单文件长期保留为单纯转发
- 新结构外面再包一层兼容层

## 9.5 第五步：统一引用

- 更新 `mod.rs`
- 更新 `use` 路径
- 更新相关调用处
- 保证外层调用者仍通过唯一入口使用能力

目标：

- 外层无需感知内部实现散落
- 内层职责比现在更清楚

## 9.6 第六步：回归验证

至少执行：

```text
cargo test --manifest-path windows/tauri-client/src-tauri/Cargo.toml
```

必要时重点关注以下窗口：

- draft 唯一性检查
- draft 提交后的 session 接管
- draft dispose cleanup
- network media 只读路径
- network media `rw + cache` 路径
- tail block 读写
- terminal error invalidation
- drop flush 行为

## 10. 验收标准

## 10.1 结构验收

- `draft_flow.rs` 已目录化或等价地拆成清晰多层模块
- `network_media.rs` 已目录化或等价地拆成清晰多层模块
- 旧单文件不再继续承担多层职责
- 新 `mod.rs` 只保留外层入口，不重新长回大文件

## 10.2 行为验收

- draft 主线行为不变
- network media 的只读 / 缓存 / invalidation / tail block 行为不变
- 不引入新的状态分叉和重复真源

## 10.3 测试验收

- 当前相关测试全部通过
- 关键风险窗口仍被覆盖：
  - draft 重复拒绝
  - draft 提交后的 live session 接管
  - draft dispose cleanup
  - bypass read/write
  - cache read/write
  - tail block
  - invalidation
  - drop flush

## 10.4 文档验收

- 如果结构变化明显，应同步更新正式文档里的代码落点
- 文档不再引用已经删除的旧单文件结构

## 11. 当前阶段结论

截至本文件更新时，可以明确收口为以下结论：

- 这轮重构的大方向没有变化，仍然是按正式边界把混杂职责拆开
- 但当前待办范围已经明显收窄
- `commands/disk` 和 `rescan` 已经完成，不再属于当前剩余任务
- 当前剩余任务只剩：
  - `network/draft_flow.rs`
  - `backend/network_media.rs`
- 其中：
  - `draft_flow` 是网络盘 draft 生命周期与提交主线的收口问题
  - `network_media` 是 backend 适配器和 cache 右侧 I/O 细节下沉问题

后续继续推进时，应严格围绕这两个文件收口，不要再把已经完成的模块重新拉回待办。
