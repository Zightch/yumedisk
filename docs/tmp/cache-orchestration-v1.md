# cache orchestration v1 草案

## 目标要求

本轮先不引入 `pre_write`，只基于当前已经存在的 `cache` 能力做结构收紧。

本草案的目标固定为：

1. 不改变当前正式行为语义

- `resident hit`
- `read miss + temp hit`
- `write miss + temp hit`
- `read/write miss + remote load`
- dirty spill
- worker flush / delete

这些行为边界本轮都不新增新语义，只重构结构。

2. 把跨层状态迁移收成唯一闸口

- 不再允许 `planner`
- `foreground`
- `spill`
- `worker`

各自直接改一半 `CacheState` 再拼成完整迁移。

3. 把当前 cache 明确拆成三层

- 底层最小能力
- 中层运行时状态与动作定义
- 上层业务编排与对外接口

4. 为后续 `pre_write` 预留结构，但不提前落任何 `pre_write` 代码

- 本轮不新建 `pre_write/`
- 不提前引入冷写状态
- 不让重构和新功能同时处于半成状态

5. 重构完成后，外部调用口仍然只保持当前 `Cache` 宿主

- `read_locked`
- `write_locked`
- `flush_and_wait`
- `wait_for_quiesce`

## 当前现状

当前 `cache` 已经完成了第一轮目录化拆分，但跨层编排仍然是散的。

### 1. 当前已有的相对干净边界

- `touched/`
  - 只负责 touched block 计算、块布局、裁切和覆盖辅助
- `resident/`
  - 只负责 resident block 存储、`2Q`、dirty ranges、pending patches
- `temp/`
  - 只负责 backend 级 `write/read/remove`

这三层本身并没有直接彼此互调很多跨层语义。

这里使用 `touched/`，是为了明确它只表达一次请求触达哪些逻辑块，不表达缓存块自身的生命周期定义。

### 2. 当前真正混杂的位置

真正的问题集中在 `cache/src/cache/` 宿主层内部。

当前：

- `planner.rs`
- `foreground.rs`
- `spill.rs`
- `worker.rs`

都能直接拿到并修改裸 `CacheState`。

也就是说，下面这些状态不是由唯一编排口提交，而是多个模块都能直接改：

- `resident`
- `spilled_dirty`
- `resident_temp`
- `active_temp_ops`
- `temp_installing_to_resident`
- `foreground_dirty_eviction_waiters`

### 3. 当前跨层迁移是散装提交的

例如现在已经存在的几类迁移：

- `resident dirty -> temp snapshot -> spilled_dirty`
- `spilled_dirty -> resident_temp`
- `resident_temp/spilled_dirty -> DeadPendingDelete`
- `DeadPendingDelete -> delete`
- `remote load complete -> resident ready`

这些迁移并不是由同一个提交口完成，而是散在不同文件中各改一段。

这导致几个风险：

1. 同一类语义有前台版本和后台版本

- 前台 miss 会触发一套 snapshot / finalize
- worker 又有另一套 snapshot / flush / delete

2. `worker` 同时承担三类职责

- 选择动作
- 执行 I/O
- 提交多层状态变化

3. `CacheState` 更像共享可写内存，而不是受控状态宿主

4. 如果现在继续接 `pre_write`

- 很容易把这种散装迁移再复制一层

### 4. 当前重构切口已经明确

既然本轮不碰 `pre_write`，那最合理的切口就是：

- 保持当前行为完全不变
- 只把“谁能提交跨层状态迁移”收紧

也就是先做 orchestration 收口，再谈新层。

## 工作内容

本轮工作只讨论当前 cache，按下面顺序推进。

### 1. 先锁范围

本轮明确不做：

- `pre_write`
- 新的冷写策略
- temp 语义改版
- 性能目标调整

本轮只做：

- 当前结构收口
- 迁移口统一
- 状态可见性收紧
- 目录与模块边界重排

### 2. 收出当前唯一编排口

后续应把当前所有跨层迁移统一回收到 `cache` 宿主。

这里的“宿主”可以继续叫 `Cache`，也可以在 `cache/src/cache/` 下再拆一个明确 orchestration 组件，但原则固定为：

- 只有宿主可以提交跨层迁移

典型迁移包括：

- `resident dirty -> snapshot temp`
- `snapshot temp -> spilled_dirty`
- `spilled_dirty -> resident install`
- `resident temp -> flush retired`
- `retired -> delete complete`
- `loading placeholder -> ready`
- `loading placeholder -> abort rollback`

### 3. 把当前结构拆成三层

#### 3.1 底层最小能力

只负责本层最小真能力，不负责业务编排。

建议保留在：

```text
cache/src/
  touched/
  resident/
  temp/
```

职责固定为：

- `touched/`
  - touched block
  - block layout
  - block 内 copy / patch 辅助
- `resident/`
  - resident block store
  - `2Q`
  - dirty ranges
  - pending patches
- `temp/`
  - backend I/O
  - `file` / `memory`

这三层都不提交跨层迁移。

#### 3.2 中层运行时状态与动作定义

这一层只负责：

- 当前 cache 运行时状态承载
- 生命周期目录
- waiter / token / in-flight 计数
- action / completion 类型

建议收成：

```text
cache/src/cache/
  state/
    mod.rs
    temp_catalog.rs
    waiters.rs
    actions.rs
```

这层应从当前 `state.rs` 里拆出稳定子组件。

具体建议如下：

- `temp_catalog.rs`
  - 收当前：
    - `spilled_dirty`
    - `resident_temp`
    - `active_temp_ops`
    - `temp_installing_to_resident`
  - 统一表达 temp 生命周期相关真状态
- `waiters.rs`
  - 收当前：
    - `foreground_dirty_eviction_waiters`
    - 其他后续等待计数
- `actions.rs`
  - 收当前：
    - `ReadBlockAction`
    - `WriteBlockAction`
    - `PrepareInsertResult`
    - `WorkerAction`
    - completion 输入类型
- `mod.rs`
  - 收总的 `CacheRuntimeState`
  - 负责组合 resident + temp catalog + waiters

这里的关键不是换名字，而是把“状态定义”和“状态提交逻辑”分开。

#### 3.3 上层业务编排与对外接口

这一层只负责：

- 计划产生
- 跨层迁移提交
- 前台读写推进
- worker completion 收尾
- 对外 `Cache` 方法

建议收成：

```text
cache/src/cache/
  orchestration/
    mod.rs
    foreground.rs
    worker.rs
    transitions.rs
    planning.rs
  right_io.rs
  lifecycle.rs
  mod.rs
```

具体建议如下：

- `planning.rs`
  - 只做“当前状态下下一步该干什么”
  - 不直接改多层状态
- `transitions.rs`
  - 只做“某个动作成功/失败后如何提交全局状态迁移”
  - 这里应成为真正的唯一提交口
- `foreground.rs`
  - 只负责前台循环：
    - 取 plan
    - 执行 I/O
    - 回交 completion
- `worker.rs`
  - 只负责后台循环：
    - 取 worker action
    - 执行 I/O
    - 回交 completion
- `mod.rs`
  - 持有对外 `Cache` 方法
  - 作为 orchestration 总入口

### 4. 明确哪些文件应该被收掉或下沉

按当前结构，下面几个点要重点收：

#### 4.1 `planner.rs`

当前问题：

- 它不只是 planner
- 还直接改：
  - `resident`
  - `resident_temp`
  - `spilled_dirty`
  - `active_temp_ops`

后续要求：

- 只保留计划逻辑
- 所有跨层提交搬去 `transitions.rs`

#### 4.2 `spill.rs`

当前问题：

- 它持有一条专门的跨层 finalize 链

后续要求：

- 不再保留为独立的半业务模块
- 其语义并入：
  - `orchestration/transitions.rs`
  - 或 `state/temp_catalog.rs`

一句话说：

- `spill` 不是稳定层
- 它是某类迁移动作，不应长期独立成并列业务模块

#### 4.3 `foreground.rs`

当前问题：

- 不只是前台执行壳
- 还会直接完成：
  - resident install
  - temp install finalize
  - waiter release

后续要求：

- `foreground` 只保留前台推进循环
- 具体迁移提交通过 orchestration completion API 完成

#### 4.4 `worker.rs`

当前问题：

- 动作选择
- I/O 执行
- lifecycle finalize

三件事绑在一起。

后续要求：

- worker 保留：
  - select action
  - execute I/O
  - report completion
- worker 删除：
  - 直接改 `resident`
  - 直接改 `temp catalog`
  - 直接改 waiters

### 5. 收紧字段访问面

本轮必须尽量把下面这件事做掉：

- 减少多个模块对裸 `CacheState` 字段的直接写访问

目标不是一步到位彻底私有化，而是至少先做到：

- temp 生命周期相关字段，不再让 `planner/foreground/worker/spill` 同时自由写
- 对这些状态的写入，统一走：
  - `temp_catalog`
  - 或 `transitions`

### 6. 收一条统一 completion 链

后续所有需要 I/O 的动作，都应统一成：

1. 宿主给 action
2. 执行 I/O
3. 回交 completion
4. 宿主提交迁移

当前就按现有能力先收下面几类 completion：

- `remote_read_success`
- `remote_read_failure`
- `temp_read_success`
- `temp_read_failure`
- `snapshot_write_success`
- `snapshot_write_failure`
- `temp_flush_success`
- `temp_flush_failure`
- `temp_delete_success`
- `temp_delete_failure`

### 7. 测试收口

本轮不新增新能力，但结构会动，所以测试重点不是功能扩展，而是回归验证：

- 现有正式行为不能变化
- 现有窗口测试不能失真
- `temp v3` 语义不能被结构改坏
- worker 收尾和等待唤醒不能回归

## 开发原则约束

本轮重构必须严格对齐 [开发原则](/C:/Users/Zightch/Desktop/driver/docs/development/development-principles.md)，其中第 5 条为主轴，其余条同步约束。

### 1. 极简核心原则

本轮只解决一个真实问题：

- 当前 cache 的跨层编排分散

因此本轮禁止：

- 借重构顺手接 `pre_write`
- 借重构顺手改冷写策略
- 借重构先做多套 orchestration 模式

### 2. 激进更新原则

本轮不保留“双轨结构”长期并存。

固定口径：

- 新的 orchestration 提交口一旦成立
- 旧的散装提交点就要删

禁止：

- 旧 `planner/foreground/spill/worker` 继续保留原写法
- 再在外面套一层新 orchestrator

### 3. 单一真实来源原则

本轮要收住两件事：

1. 关键运行时状态只有一个真宿主

- `resident`
- temp 生命周期目录
- waiter 计数

2. 关键状态迁移只有一个真提交点

- 不再允许多个模块分别改一半

### 4. 边界闸口原则

本轮的边界闸口不是输入校验，而是“迁移提交闸口”。

固定要求：

- 底层只返回本层结果
- 不跨层提交业务状态
- 上层 orchestration 是唯一迁移闸口

### 5. 结构重构与层次依赖原则

这是本轮主轴。

#### 5.1 本轮要拆什么

1. 拆 `state.rs`

从一个大运行时状态文件，拆成：

- `state/mod.rs`
- `state/temp_catalog.rs`
- `state/waiters.rs`
- `state/actions.rs`

2. 拆当前 `cache/src/cache/` 的混杂职责

把现在交错的：

- planning
- foreground execution
- spill finalize
- worker finalize

拆成：

- `orchestration/planning.rs`
- `orchestration/foreground.rs`
- `orchestration/worker.rs`
- `orchestration/transitions.rs`

3. 拆“执行 I/O”和“提交迁移”

当前很多函数同时做这两件事，后续必须拆开。

#### 5.2 本轮要收什么

1. 收掉 `spill.rs` 作为独立并列业务模块

- 它不是稳定层
- 它只是某类迁移语义

2. 收掉 `foreground` 和 `worker` 中顺手提交多层状态的逻辑

这些提交统一回收到 `transitions.rs`

3. 收掉 temp 生命周期散在多个模块中的直接写

统一收成 `temp_catalog`

#### 5.3 本轮分哪些层

固定三层：

1. 底层最小能力

- `touched/`
- `resident/`
- `temp/`

2. 中层状态与动作

- `cache/state/`

3. 上层业务编排与对外接口

- `cache/orchestration/`
- `cache/mod.rs`
- `cache/lifecycle.rs`
- `cache/right_io.rs`

依赖方向固定为：

```text
touched/resident/temp
  <- state
  <- orchestration
  <- cache mod
```

底层不反向依赖 orchestration。

#### 5.4 本轮目录组织怎么收

本轮目录组织要求明确如下：

```text
cache/src/
  touched/
  resident/
  temp/
  cache/
    state/
      mod.rs
      temp_catalog.rs
      waiters.rs
      actions.rs
    orchestration/
      mod.rs
      planning.rs
      transitions.rs
      foreground.rs
      worker.rs
    right_io.rs
    lifecycle.rs
    mod.rs
```

其中：

- `spill.rs` 不再作为长期目标文件
- `planner.rs` 不是长期目标文件名，后续应收成 `planning.rs`
- `state.rs` 不是长期目标文件名，后续应收成 `state/` 目录

也就是说，本轮不是简单改名字，而是按稳定子组件目录化。

#### 5.5 本轮先后顺序

固定顺序如下：

1. 先定义新的层次和目录目标
2. 再拆动作类型和运行时状态
3. 再抽出统一 transitions 提交口
4. 再让 foreground/worker 改成只执行和回传
5. 最后删除旧的散装迁移写法

不能反过来做成：

- 先加新层
- 旧逻辑不删
- 双轨长期共存

### 6. 删除优先原则

本轮只要新迁移口稳定，旧迁移点就应删除。

重点删除对象：

- `spill.rs` 这类中间态模块
- 旧的跨层直接写代码
- 已失去必要性的临时桥接函数

### 7. 测试覆盖原则

本轮虽然不改正式行为，但属于典型的：

- 状态流转重构
- 并发模型重构
- worker 收尾重构

因此必须补或回归验证：

- temp hit 读写窗口
- ack 前后窗口
- temp slot 背压
- worker flush / retry / delete
- same-block 并发 miss

### 8. 文档跟随实现原则

本轮是结构重构，所以文档必须同步收口：

- 当前草案描述的是“本轮目标结构”
- 真代码一旦落定
- 正式文档就要改成当前真实结构

禁止：

- 代码已经收完
- 文档还长期保留旧的 `planner/spill` 结构口径

## 一句话结论

这版 `cache orchestration v1` 不讨论 `pre_write`，只做一件事：

- 先把当前 cache 的跨层迁移收成唯一 orchestration 闸口

并且按开发原则第 5 条，把现有结构明确拆成：

- 底层最小能力
- 中层状态与动作
- 上层业务编排与对外接口

等这层稳定后，再接 `pre_write`，这样不会把重构和新功能同时做成半个状态。
