# cache 论文草案

## 文档定位

本文不是正式论文正文，而是当前 `cache` 技术论文的起稿提纲。

目标不是本科毕设式实现说明，而是面向有含量期刊的系统设计论文。主角不是单一 `LRU` 或单一缓存池，而是面向网络块设备写路径和一致性问题的分工协同式多阶段缓存架构。

当前提纲只基于已经进入正式代码和正式文档的能力收口，不再回到历史方案。

---

## 一、建议立题

### 1.1 推荐题目方向

可以优先围绕下面三种口径起题：

1. 面向远端可写块设备的分工协同式多阶段缓存架构
2. 面向网络块 I/O 的一致性保持型 staged writeback cache
3. 面向冷写 miss 优化与前后台执行解耦的网络块缓存系统

### 1.2 推荐英文标题候选

1. `A Regime-Oriented Multi-Stage Cache for Network-Backed Writable Block Devices`
2. `Consistency-Preserving Staged Writeback Caching for Remote Block I/O`
3. `Decoupling Foreground Decisions from Heavy I/O in a Multi-Queue Network Block Cache`

### 1.3 不建议的立题方式

下面几种题法会把论文拉低成普通实现报告：

- 把主问题写成“设计了一个 LRU 缓存”
- 把主问题写成“做了一个带 temp 的写回缓存”
- 把主问题写成“实现了一个网络磁盘客户端”
- 把贡献写成接口、工程量或代码规模

---

## 二、论文核心问题

### 2.1 真实问题

当前 `cache` 面对的是远端可写块设备，不是本地内存缓存。

因此核心困难不是“命中率最大化”这么简单，而是下面四件事同时成立：

1. 热数据应由 resident 稳定吸收，避免重复远读
2. 大工作集顺序写不能退化成每次 partial write 都先整块 remote read
3. dirty 数据在 resident、temp、远端之间迁移时不能制造读写不一致窗口
4. 前台路径不能直接承接重 I/O，否则在高并发 flush / drain / install 下会把系统拖入严重卡顿

### 2.2 为什么传统单层缓存不够

如果只用单一 resident 池加 writeback：

- 热命中问题能解决一部分
- 冷写 miss，尤其是 partial-block 写，会被 `read-before-write` 拖垮
- dirty eviction 和 flush 生命周期容易造成权威副本切换窗口
- 前后台一旦共享重 I/O 路径，就会把本可并行推进的链路串行化

因此单一池、单一替换策略并不能完整覆盖当前问题域。

---

## 三、论文主张

本文应主张：

`cache` 不是单一缓存池，而是一个按 workload regime 分工的多阶段缓存系统。它通过 `touched / resident / pre_write / temp / orchestration / execution / worker` 的明确拆层，把热路径、小工作集顺序性、冷写 miss、dirty spill、后台 flush 和一致性迁移分别吸收到不同组件中，并通过前台裁决与重 I/O 执行解耦，兼顾一致性、并发推进和顺序写性能。

这句话基本可以作为摘要和引言的总论点。

---

## 四、可主打的贡献点

建议论文只收 4 个贡献，不要过多分散。

### C1. 分工协同式多阶段块缓存模型

提出一种面向远端可写块设备的多阶段缓存模型，而不是单一 resident 池。

核心分层：

- `touched` 负责字节请求到块请求的映射
- `resident` 负责热点和 `2Q`
- `pre_write` 负责冷写 miss 聚合
- `temp` 负责 authoritative staging / spill / flush
- `orchestration + execution + worker` 负责裁决、执行和后台推进解耦

### C2. 面向冷写 miss 的 `pre_write` 聚合机制

提出 `pre_write` 作为冷写 miss 的第一落点。

它先吸收 partial cold writes，延后 `read-before-write`，并在：

- 满整块
- 到达 TTL
- 容量回收

这三类时机把数据 handoff 到 temp。

这使大工作集顺序写不再天然退化成“每次都先整块补读”的路径。

### C3. 面向 temp 生命周期的一致性语义

提出 `Alive -> DeadPendingDelete` 的 temp 生命周期口径：

- `Alive` 期间，temp 仍是可命中的权威副本
- flush 已获远端 ACK 后，temp 进入 `DeadPendingDelete`
- 新请求不再命中它，但旧 reader 允许完成

这解决的是 temp 生死边界上的读写窗口问题，而不是简单的“是否删文件”问题。

### C4. 前台裁决与重 I/O 执行解耦

提出前台只裁决、排队、等待、重判，所有 temp/right 同步重 I/O 全量下沉到 job runtime 和 worker 执行层。

它的价值不只是代码结构更清晰，还直接对应系统响应性问题：

- 避免前台路径持有重 I/O
- 避免阻塞链错误放大
- 避免后台 flush/send 压力把前台拖成整机卡顿

---

## 五、推荐论文主线

### 5.1 不要按“模块说明书”来写

如果正文按模块顺序平铺：

- touched 是什么
- resident 是什么
- temp 是什么

那会很像内部设计文档，不像期刊论文。

### 5.2 推荐按“问题递进”写

正文主线建议是：

1. 单层网络块缓存的局限
2. 目标问题与设计约束
3. 多阶段架构总览
4. 冷写 miss 与一致性语义
5. 前后台执行解耦与并发推进
6. 评测与对比

这样论文读起来会更像系统设计研究。

---

## 六、建议章节结构

### 第 1 章 引言

引言应该明确：

- 问题场景是远端可写块设备
- 痛点不是单纯命中率，而是冷写 miss、一致性迁移、前后台重 I/O 干扰
- 现有简单 resident/writeback 结构不足
- 本文提出多阶段协同缓存架构
- 简述贡献点

### 第 2 章 背景与问题定义

建议定义以下背景：

- 左侧是任意字节范围读写
- 右侧是固定块 I/O
- 远端存在显著时延
- flush / spill / install / materialize 都可能并发出现

这里应明确定义问题：

- `hot read`
- `cold read miss`
- `cold partial write miss`
- `dirty eviction`
- `spilled dirty`
- `authoritative temp`

### 第 3 章 设计目标与约束

建议收成下面几条：

1. 热路径必须轻
2. 冷 partial write 不能每次都整块补读
3. dirty 数据迁移时必须保持权威副本明确
4. 前台不能做重 I/O
5. worker 节拍不能被阻塞链打乱
6. 结构边界必须清晰，组件间不直接乱改对方内部状态

### 第 4 章 系统架构

这一章给总图。

建议放一张总结构图：

`BackendRust -> touched -> orchestration -> state -> resident / pre_write / temp -> execution / worker -> DiskSession`

这里重点是讲每层“为什么存在”，而不是 API 枚举。

### 第 5 章 冷写 miss 与多阶段写路径

这章是论文核心之一。

应重点讲：

- 为什么 `resident miss + authoritative temp miss` 不能立刻整块补读
- `pre_write` 如何吸收 partial cold writes
- 满整块、TTL、容量压力三种 drain 条件
- `pre_write -> temp` 为什么不回写 resident
- `read miss` 命中 `pre_write` 时如何做物化

这里需要一张写路径时序图。

### 第 6 章 temp 权威语义与一致性

这章重点不是 backend，而是语义：

- resident dirty snapshot
- spill
- alive temp flush
- ACK 后 retire
- `DeadPendingDelete`
- 旧 reader 保护

这里需要写出正式不变量。

### 第 7 章 执行模型与并发推进

重点讲：

- 前台只做裁决、排队、等待、重判
- execution 是唯一同步重 I/O 边界
- exec job 与 send job 分离
- `temp_io_parallelism` 只约束 send worker
- `HeavyIoGate` 如何约束同步重 I/O 峰值

这里要解释为什么这不仅是“代码好看”，而是系统稳定性的关键。

### 第 8 章 实现与工程细节

这一章可以简要讲：

- `2Q = FIFO + LRU`
- `pre_write` slots / ttl
- `temp` backend
- slot 语义
- send worker 语义

不要过多铺开接口细节，避免从论文退化成 SDK 文档。

### 第 9 章 实验评估

实验要围绕“结构性问题是否被解决”。

不要只报吞吐。

要回答：

1. 热数据是否真正脱离远端
2. 冷读 miss 是否仍能并发推进
3. 整块写是否消除了不必要补读
4. partial cold write 的补读是否收敛
5. temp 生命周期问题是否被解决
6. 前台重 I/O 是否已被下沉
7. 高并发 send 下系统是否仍稳定

### 第 10 章 相关工作

相关工作建议分三类：

1. 操作系统页缓存 / buffer cache / writeback cache
2. SSD / 块设备混合缓存
3. 远端存储或网络块设备缓存

重点不是罗列论文，而是说明：

- 现有工作通常偏向单层缓存或替换策略
- 本文更强调分阶段写路径、一致性语义和执行解耦

### 第 11 章 结论

结论只重申三件事：

- 为什么单层结构不够
- 多阶段协同结构解决了什么
- 哪些问题还可继续研究

---

## 七、论文中必须出现的“硬内容”

如果没有下面这些内容，论文容易变成工程总结。

### 7.1 架构图

至少需要：

1. 总体结构图
2. 读路径决策图
3. 写路径决策图
4. temp 生命周期图
5. 前台与 worker 交互图

### 7.2 状态与不变量

建议正式写出至少 5 条：

1. dirty 数据离开 resident 前，必须已经有合法 successor
2. `spilled_dirty(Alive)` 在 flush ACK 前始终可作为权威读取来源
3. `DeadPendingDelete` 不再接受新命中，但必须允许旧 reader 完成
4. 同块同一时刻不能存在冲突的 handoff reservation
5. 前台不直接执行 temp/right 同步重 I/O

### 7.3 阻塞链定义

论文里要明确：

- 哪些等待是块级局部等待
- 哪些等待是容量背压
- 哪些等待绝不能扩散到整个系统
- 为什么 worker 不能被阻塞成节拍紊乱

### 7.4 结构性性能指标

建议不要只给 `MB/s`，而是至少给：

- 后端并发度
- 后端 I/O 放大率
- temp flush 并发度
- 前台 heavy I/O 占比
- worker heavy I/O 占比
- wait 次数和等待时间

---

## 八、实验矩阵建议

### 8.1 对照组

建议至少做 4 组：

1. `NoCache`
2. `ResidentOnly`
3. `Resident + Temp`
4. `FullDesign = Resident + Temp + PreWrite + Orchestration/Worker split`

如果一次性做不完，最少也要保证：

- `Resident + Temp`
- `FullDesign`

### 8.2 核心实验

建议收下面 7 组实验：

1. 热读收益
2. 并发冷读并行度
3. 整块写放大率
4. partial cold write 补读收敛
5. temp 压力下的前台影响
6. temp send 并发与系统稳定性
7. 前台重 I/O 下沉前后对比

### 8.3 典型 workload

建议分别覆盖：

- 小工作集顺序读写
- 大工作集顺序写
- 随机 `4KiB` 写
- 读写混合
- temp 压力场景

### 8.4 关键输出

每组实验建议至少给：

- 吞吐
- `right_read_ops/right_write_ops`
- `right_read_bytes/right_write_bytes`
- `temp_read_ops/temp_write_ops/temp_delete_ops`
- `peak_right_in_flight`
- `peak_temp_flush_in_flight`
- `foreground_heavy_io`
- `worker_heavy_io`
- `wait_*`

---

## 九、当前已经具备的论文素材

结合当前代码和已有测试座子，已经有潜力进入论文材料的内容包括：

1. 正式组件分层已经清晰
2. `temp v3` 已收住生命周期窗口问题
3. `pre_write v1` 已经进入正式代码
4. `foreground heavy I/O -> worker` 的结构重构已经完成
5. `tempio=64` 在联调压测下已不再复现整机卡顿
6. 结构性性能回归文档和测试指标口径已经建立

这说明现在不是从零构思，而是已经有系统论文骨架。

---

## 十、当前还缺的数据与材料

如果要冲有含量期刊，当前还建议补下面这些内容。

### 10.1 量化 `pre_write` 的收益

要明确回答：

- 相比无 `pre_write`，大工作集顺序写提升多少
- 相比直接 `read-before-write`，后端补读减少多少
- `pre_write_ttl` 与 `pre_write_slots` 对吞吐的影响是什么

### 10.2 量化执行解耦的收益

要明确回答：

- 前台执行重 I/O 时，系统出现了什么症状
- 下沉到 worker 后，这些症状如何消失
- 改造前后 `foreground_heavy_io` / `worker_heavy_io` 如何变化

### 10.3 量化 temp 一致性语义

要给出时序测试或 hook 测试证明：

- temp 活着时并发读能正确命中
- ACK 前后不会读到旧数据
- `DeadPendingDelete` 不会误伤已有 reader

### 10.4 补充 baseline

如果期刊审稿较严，最好补一个简单 baseline：

- 不带 `pre_write` 的版本
- 或关闭某个关键阶段的消融实验

这样论文说服力会明显更强。

---

## 十一、摘要写作建议

摘要不要从“缓存很重要”这种泛化句子起手。

建议摘要结构是：

1. 远端可写块设备缓存的特殊难点
2. 单层 resident/writeback 结构的不足
3. 本文提出的多阶段协同架构
4. 两三个最关键设计点
5. 一句话实验结论

摘要必须明确写出：

- `cold partial write miss`
- `authoritative temp`
- `foreground/worker decoupling`

这样论文的识别度才够高。

---

## 十二、写作风险

### 12.1 最大风险

最大风险是把论文写成“工程说明文”。

常见表现：

- 只讲模块，不讲问题
- 只讲 API，不讲设计约束
- 只报吞吐，不讲结构性指标
- 只说实现复杂，不说为什么必要

### 12.2 第二个风险

把论文写成“新替换策略论文”。

当前系统真正有含量的地方不在于：

- FIFO 多大
- LRU 多大

而在于：

- 多阶段写路径
- temp 一致性语义
- 执行模型与阻塞链治理

### 12.3 第三个风险

没有把“代码中真实做成的东西”和“论文里声称的能力”对齐。

因此正文必须始终以当前正式文档和当前正式代码为准。

---

## 十三、下一步建议

建议按下面顺序推进论文材料：

1. 先定中文题目和英文题目各 1 个
2. 先写一版中英文摘要
3. 先画 3 张核心图
4. 先补最关键的 2 组消融实验
5. 再开始写正文

如果继续往下走，下一份文档可以直接落：

- `cache-paper-abstract-v1.md`
- `cache-paper-figures.md`
- `cache-paper-experiment-plan.md`

---

## 十四、一句话结论

这篇论文最合适的定位，不是“做了一个 cache”，而是：

提出了一种面向网络可写块设备的分工协同式多阶段缓存架构，通过 `pre_write` 冷写聚合、temp 权威生命周期语义以及前台裁决与重 I/O 执行解耦，同时解决顺序冷写退化、一致性窗口和系统级响应性问题。
