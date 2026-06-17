# temp v3 执行计划

> 状态：已完成归档。
>
> `temp v3` 的窗口、一致性、slot、reader、retire/delete 已经落地并回归通过。
>
> 后续主问题不再是 temp，本稿不再继续扩展；后续应转到 `cold-chain`，重点是 `cold write`。

## 0. 文档目的

本稿不是设计草图，而是 `temp v3` 的落地执行单。

目标是把本轮工作固定成一条明确顺序：

1. 先补 `temp v2` 窗口观察测试
2. 再按 `cache-temp-v3.md` 的约束做重构
3. 最后回跑窗口观察和性能指标，确认这轮没有把性能打坏，并且窗口问题被真正修掉

本稿默认只收 `temp` 这一层，不顺手把整条冷链一起展开。冷链问题后续单独收，不在本稿里混做。

## 1. 目标要求

本轮 `temp v3` 至少要满足下面几条正式要求：

1. `resident miss` 命中活着的 `temp` 时，允许直接从 `temp` 取数，而不是一律等远端
2. `read miss + temp hit` 只服务当前读请求，不安装 `resident`
3. `write miss + temp hit` 从 `temp` 读出完整块，再按正常路径安装到 `resident` 并应用 patch
4. `temp` 在远端 ACK 前，必须持续可作为该份 snapshot 的权威数据源
5. `temp` 在远端 ACK 后，必须切到 `DeadPendingDelete`，不再接受新的 `temp hit`
6. `DeadPendingDelete` 一成立，就立即释放一个 `temp slot`
7. 已经在死亡前进入 `temp` 读路径的请求，允许继续完成；新请求不得再命中这份已死亡 `temp`
8. `temp` 不回写 `resident` 真状态；`resident` 的存在、dirty、淘汰、flush 仍按自身规则推进
9. `temp.read` / `temp.write` / `temp.delete` / `right.read` / `right.write` 必须全部锁外执行
10. 新语义补完后，顺序读写性能不能因为本轮重构明显倒退

## 2. 当时现状

以下内容是启动本轮工作时的代码现状，不按后续实现结果回写：

1. `temp` 当前是 writeback staging，不是常规前台命中层
2. `spilled_dirty` 当前再次被前台读写碰到时，语义是 `WaitForFlush`，然后再按普通 remote miss 处理
3. worker 已经是多飞并行，不是单飞
4. `temp_slots` 当前同时约束 live temp 数和 in-flight temp 操作数
5. 当前 `TestHooks` 与 `ManualGateController` 已经存在，hook 点覆盖：
   - `BeforeRightRead`
   - `AfterRightRead`
   - `BeforeRightWrite`
   - `AfterRightWrite`
   - `BeforeDirtyVictimSpillTempWrite`
   - `AfterDirtyVictimSpillTempWrite`
6. 当前测试座子已经在 `cache` crate 内，适合直接补窗口观察，不需要额外搭一套外部 harness
7. 当前性能测试已经有独立座子，可以直接作为本轮重构前后的回归基线

这意味着本轮不是从零开始设计，而是在已有 `temp staging + worker 多飞 + test hooks + perf tests` 基础上，补齐 `temp` 作为 miss 特殊数据源的语义与状态机。

## 3. 本轮核心问题

### 3.1 temp 读写不一致窗口

当前关键窗口不是“temp 在发送期间是否可读”，这一点语义上已经可以定义得很清楚：

- 只要 `temp` 还活着，它就应该持续可读

真正的问题在于：

1. 某脏块已经从 `resident` 淘汰或 flush 成 `temp`
2. `temp` 正在向远端发送，或者刚收到远端 ACK
3. 同块新的前台读写此时进入

如果当前 `temp` 已经被过早判死或过早删除，新请求就会直接 miss 到远端，产生两类错误：

- 读请求可能读到旧内容
- 写 miss 可能被迫回远端读整块旧数据，再把新 patch 混进去

### 3.2 当前窗口必须先被观测到

在没有窗口观察测试之前，后续重构容易陷入“改了一堆状态，但没有证明当前问题真的存在或已经消失”。

所以本轮第一步不是直接重构，而是先把窗口打成受控测试：

- 写一个块
- 让它进入 `temp`
- 在 `temp` 存在期间或 `ACK -> 判死` 交界处再次读这个块
- 观察当前到底读到了什么

这一步必须依赖 `test hook` 卡住时序，不能靠线程调度碰运气。

## 4. 本轮范围

### 4.1 纳入本轮

1. `temp` 生命周期明确化
2. `read miss + temp hit` / `write miss + temp hit` 路径补全
3. `DeadPendingDelete` 与 slot 释放口径落地
4. `temp` 死亡窗口观测测试
5. `temp` 相关重构后的性能回归

### 4.2 不纳入本轮

1. 冷链整体方案重做
2. 仅靠一个 `32KiB` 整块判定去解决顺序读写冷链问题
3. `resident` / `2Q` 总体策略重做
4. 业务层协议调整
5. 与 `temp` 无关的通用框架抽象

## 5. 开发原则约束

本轮严格受 `docs/development/development-principles.md` 约束，执行时按下面口径收：

### 5.1 极简核心原则

先把最小闭环做通：

- 先验证窗口
- 再补最小必要状态机
- 最后回归验证

不在第一版里顺手做冷链总方案、泛化缓存层、额外调度平台。

### 5.2 激进更新原则

如果旧的 `WaitForFlush` 路径已经与 `temp v3` 目标冲突，就直接替换到新语义，不保留长期双轨。

允许存在短暂过渡分支，但不允许把 v2/v3 两套正式语义长期并存。

### 5.3 单一真实来源原则

本轮必须明确唯一事实源：

1. `temp` 是否活着，只能由 `temp` 生命周期状态决定
2. `resident` 当前块状态，只能由 `resident` 自己的状态决定
3. `temp slot` 是否已占用，只能由统一 slot 计数口径决定

禁止做法：

- 同一份 `temp` 的存活事实在多个表里并行维护
- `temp` 死亡与 `resident` 状态通过隐式约定联动
- 用布尔补丁把 `Alive` / `DeadPendingDelete` / 删除收尾散在多处

### 5.4 边界闸口原则

`resident miss` 是否转 `temp hit`，必须收口到唯一判定入口。

不能出现：

- 读 miss 一套 temp 判定
- 写 miss 另一套 temp 判定
- worker flush 成功后再由别处偷偷改语义

建议固定成统一的 miss 入口裁决：

1. 先判 resident
2. resident miss 后判 temp 生命周期
3. 再决定走 `temp` 还是 `remote`

### 5.5 结构重构与层次依赖原则

这轮若需要拆状态或执行路径，目标不是多包一层，而是拆开职责：

1. miss 裁决层
2. temp 生命周期层
3. temp/right IO 执行层
4. worker 推进层

如果现有文件继续膨胀，允许按稳定语义前缀拆目录或子模块，但不为“好看”搬文件。

### 5.6 删除优先原则

新增 `temp v3` 状态后，要同步删除已经失效的旧分支、旧注释、旧测试口径，避免“新状态已落地，旧语义还在旁边半生不熟地活着”。

### 5.7 测试覆盖原则

本轮属于典型的并发 / 状态 / 时序窗口改动，测试必须优先覆盖：

1. `temp` 存活期间读到最新内容
2. `ACK -> 判死 -> 删除` 交界窗口
3. `write miss + temp hit` 不回远端读旧块
4. 并发读命中同一活着的 `temp`
5. 重构后性能不退化

### 5.8 文档跟随实现原则

实现一旦落地，本稿和 `cache-temp-v3.md` 都要继续跟实现同步，不保留“设计上这样想、代码上其实那样跑”的分叉描述。

## 6. 第一阶段：补 temp v2 窗口观察

### 6.1 阶段目标

在当前代码基础上，先把“temp 存活窗口里再次读取同块时，是否可能读到旧内容”做成可重复、可卡时序、可稳定复现的测试。

### 6.2 必须直接写进测试座子

这一步不做外部脚本，不做临时手工验证。

窗口观察测试直接写进现有测试座子：

- 正确性测试进入 `cache/src/cache/tests.rs`
- 如后续体积明显变大，再考虑拆分到同 crate 内专用测试模块

测试必须能长期保留，作为后续 `temp v3` 的正式回归项。

### 6.3 第一条窗口观察内容

第一条观察先固定成下面这件事：

1. 对某块写入新内容
2. 通过淘汰或 flush 让该块进入 `temp`
3. 在该 `temp` 仍存在期间，再次读取同一块
4. 判断读回的是新内容还是旧内容

这里的“旧内容”指右侧远端原先内容，不是别的随机脏值。

### 6.4 为什么必须用 test hook

如果不加闸门，这类测试只是在赌线程调度。

纯靠 `sleep` 或“多跑几次看能不能撞上”会导致两个问题：

1. 测试不稳定
2. 即使失败了，也说不清失败落在哪个状态切点

因此这一步必须用 `TestHooks + ManualGateController` 固定时序。

### 6.5 第一阶段允许的最小代码改动

第一阶段允许做的代码改动只有两类：

1. 补窗口观察测试本身
2. 为了卡住必要状态切点，补最小数量的新 `HookPoint`

这里明确禁止：

- 先借机把 `temp` 状态机直接重构掉
- 在“观察测试”阶段偷偷改行为语义
- 为未来想象场景提前铺一整套泛化 hook 系统

### 6.6 建议补的 hook 切点

当前已有 hook 点主要覆盖：

- `dirty victim spill temp write`
- `right read`
- `right write`

但窗口观察要稳定卡住 “temp 仍活着 / temp 已收到 ACK / temp 即将判死” 的边界，当前很可能还不够。

因此第一阶段允许按最小原则补 1 到 3 个精确切点，例如：

1. `BeforeTempFlushRead`
2. `BeforeTempFlushRightWrite`
3. `AfterTempFlushAckBeforeRetire`

是否采用这几个名字不重要，重要的是：

- hook 要直接对准 `temp` 生命周期关键切点
- 不要只在更外围的 right IO 上做模糊阻塞

### 6.7 观察输出要求

第一阶段测试至少要能回答下面三个问题：

1. 当前代码在 `temp` 存活期间再次读该块，是否可能回到远端
2. 当前代码在 `ACK` 前后这段窗口里，是否存在读旧内容路径
3. 当前代码的行为到底是稳定等 flush，再 remote 读，还是已经有局部直接用 `temp` 的路径

### 6.8 第一阶段验收

第一阶段完成的标志不是“测试通过”，而是：

1. 已有一条稳定、受控、可重复的窗口观察测试
2. 测试不依赖猜调度
3. 测试结果能明确刻画当前 v2 行为
4. 后续重构可直接复用这条测试做前后对比

## 7. 第二阶段：按 v3 约束做重构

### 7.1 阶段目标

把当前 `temp` 从“只做 writeback staging，前台 miss 统一等 flush/remote”推进到 `cache-temp-v3.md` 里定义的正式语义。

### 7.2 重构后的正式语义

第二阶段实现完成后，应固定为：

1. `temp Alive` 时，可作为该块 snapshot 的权威来源
2. `read miss + temp hit`：直接从 `temp` 读，本次返回，不落 `resident`
3. `write miss + temp hit`：从 `temp` 读整块，安装到 `resident`，再 patch
4. `ACK` 后进入 `DeadPendingDelete`
5. `DeadPendingDelete` 立即释放 slot，但不立刻物理删除
6. 已登记 reader token 的旧读可以继续完成
7. 死亡后的新请求直接走 remote miss

### 7.3 第二阶段工作内容

1. 明确 `temp` 生命周期状态
2. 把 miss 路径接到统一的 `temp hit` 判定入口
3. 引入 reader token 或等价保护，确保 `DeadPendingDelete` 不会删掉正在被读取的 `temp`
4. 为 `write miss + temp hit` 增加 install-to-resident 的单飞协调
5. 调整 slot 计数口径，使 `DeadPendingDelete` 不再占用 `temp_slots`
6. 清理与旧 `WaitForFlush` 语义冲突的路径、测试和注释

### 7.4 resident 与 temp 的边界要求

本轮必须守住这条边界：

- `temp` 可以作为 miss 的临时数据源
- 但 `temp` 不是新的 resident 平级缓存层

也就是说：

1. `read miss + temp hit` 不得偷偷回填 resident
2. `temp` 的 ACK / retirement 不得偷偷修改 resident 真状态
3. resident 的正常淘汰、dirty、flush 路径仍按自身主链推进

### 7.5 write miss temp hit 的特别要求

`write miss + temp hit` 不能简单套 `read miss` 逻辑，因为它最终要 materialize 到 resident。

这里必须明确收住两件事：

1. 整块权威来源是 `temp`，不是 remote
2. 同块并发写 miss 不能重复启动多次 `temp -> resident` 安装

因此第二阶段需要单独的“安装中”协调状态，作为外层单飞，不混进 resident 真状态。

### 7.6 异步点要求

重构时必须统一收住异步边界：

1. 所有 `temp/right` IO 均锁外执行
2. 锁内只做状态裁决、reservation、finalize、notify
3. 不允许出现“拿着 temp token 再等 resident slot，同时持锁”的多重嵌套等待

如果第二阶段为了图省事，把新状态堆到旧锁路径里，最后很容易把死锁图和等待图做脏。

### 7.7 第二阶段不允许的做法

1. 先加一层兼容壳，把 v2 / v3 两套正式语义长期并存
2. 把 `Alive` / `DeadPendingDelete` 只写进文档，不把状态机做实
3. 让 slot 释放口径和删除口径继续混在一起
4. 通过 `sleep`、轮询、隐式约定维持 reader 安全
5. 顺手把冷链问题混进本阶段一起改

### 7.8 第二阶段验收

第二阶段完成时，应能静态说明并动态验证：

1. miss 入口对 temp 的判定只有一个正式闸口
2. `read miss` 与 `write miss` 命中 `temp` 的行为差异已收成唯一正确口径
3. `DeadPendingDelete` 会立即释放 slot
4. 物理删除严格晚于 reader token 清空
5. 当前实现不存在明显的锁内 IO 和多重嵌套等待问题

## 8. 第三阶段：窗口回归与性能回归

### 8.1 阶段目标

在重构完成后，用同一套窗口观察和性能测试，证明两件事：

1. `temp` 窗口问题已经修复
2. 本轮重构没有把现有性能打坏

### 8.2 窗口回归要求

第一阶段建立的窗口观察测试必须保留，并在第二阶段后重新执行。

回归结果至少要证明：

1. `temp Alive` 期间再次读同块，不会读回远端旧内容
2. `write miss + temp hit` 不会回远端读整块旧值
3. `ACK -> DeadPendingDelete` 交界点的新旧请求分流符合预期

### 8.3 性能回归要求

本轮至少回跑当前已有的 `cache_perf_tests`，重点关注：

1. 热读路径不受影响
2. 冷读并发不受影响
3. 基线全块冷写行为没有意外退化
4. `temp slot` 压力下 resident hit 仍然快速
5. 多飞 temp flush 并发峰值不被打回单飞

### 8.4 重点性能指标

回归时重点看下面这些已有或可直接延用的指标：

1. `peak_temp_in_flight`
2. `peak_temp_live`
3. `temp_read_ops`
4. `temp_write_ops`
5. `temp_flush_completions`
6. `wait_temp_slot_count`
7. `wait_temp_slot_time`
8. `right_read_ops`
9. `right_write_ops`

其中最关键的不是“绝对数值必须多漂亮”，而是：

1. 没有因为补 `temp hit` 路径而额外引入明显的 remote read 放大
2. 没有把已有多飞 temp flush 打回到近似单飞
3. 顺序读写相关路径没有出现肉眼可见的性能坍塌

### 8.5 第三阶段验收

第三阶段通过的标志是：

1. 第一阶段的窗口观察测试在新实现下稳定通过
2. 现有性能测试无明显倒退
3. `temp` 路径新增语义没有破坏现有并发推进能力
4. quiesce / invariant 检查保持通过

## 9. 建议执行顺序

建议严格按下面顺序推进，不倒着做：

1. 先补窗口观察测试
2. 只为窗口观察补最小 hook 点
3. 跑出当前 v2 行为结果
4. 再做 `temp v3` 状态与 miss 路径重构
5. 清理冲突的旧测试、旧注释、旧分支
6. 回跑窗口观察测试
7. 回跑性能测试
8. 最后更新设计文档与执行文档口径

## 10. 本稿验收口径

本稿对应的开发完成标准如下：

1. `docs/tmp/todo-temp-v3.md` 与 `docs/tmp/cache-temp-v3.md` 口径一致
2. 第一阶段窗口观察已落进正式测试座子
3. 第二阶段实现已按 `temp v3` 正式语义收口
4. 第三阶段窗口与性能回归都已执行
5. 文档、测试、实现三者不再各说各话

## 11. 当前结论

`temp v3` 这轮最重要的不是“再多讲一遍设计”，而是把下面这条工作顺序做实：

1. 先把窗口问题用 hook 固定观察出来
2. 再按开发原则把 `temp` 状态机与 miss 路径收成唯一正确实现
3. 最后用同一套窗口与性能测试证明这轮改动既修了问题，也没有打坏现有并发和性能

只有这样，这轮 `temp` 重构才不是“感觉上更合理”，而是“行为、状态、性能都被正式钉住”。

## 12. 归档备注

本稿对应目标当前已经完成。

后续未完成项不在 temp 层，而在 `cold-chain`：

- 顺序 cold read / cold write miss 分流
- full-block cold write bypass
- partial sequential write 的按块累计覆盖
