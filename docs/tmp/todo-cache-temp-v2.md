# cache temp v2 草案

## 0. 背景

当前 `cache` 的 `temp` 路径已经不只是一个“落盘细节”，而是整个 dirty spill / flush 流程中的中间层。

它的实际角色已经是 resident 后侧的 writeback staging：

- resident 装不下的 dirty block 会先转成 `temp` 上的快照
- 或者由 worker 再从 `temp` flush 到右侧

这说明当前讨论重点已经从“要不要把 temp 收回去”变成“在现有 writeback staging 语义下，剩余哪些执行细节还要继续收紧”。

但当前实现里，`temp` 的配置和执行模型还有两类值得继续收的点：

- 前台 spill 仍在主流程里同步执行 temp IO
- 文档和认知上还残留旧的 `rehydrate` / 单路推进描述

因此，这一轮建议把 `cache temp` 再收一个版本，正式把下面两件事拆清：

- `temp` 的介质类型
  - `memory`
  - `file`
- `temp` 的数量语义
  - 一个 `temp` 数量同时代表：
    - 最多允许存在多少个 temp block
    - 最多允许并发推进多少个 temp 操作

## 1. 当前现状

## 1.1 配置语义已经收成 backend + slots

当前 `CacheConfig` 已经是：

- `temp_backend`
- `temp_slots`
- `temp_dir`

这说明当前配置语义已经明确成：

- `temp` 可以是 `file` 或 `memory`
- 容量单位是统一的 `temp_slots`

## 1.2 当前数量语义已经落到代码

当前代码里：

- `spilled_dirty.len() + resident_temp.len()` 表示 live temp 数
- `active_temp_ops.len()` 表示 in-flight temp 数
- 两者都受 `temp_slots` 约束

直接结果是：

- `temp_slots` 已经不是纯 backlog 深度
- 它同时约束 live temp 和 in-flight temp
- 并发推进能力已经是代码语义的一部分

## 1.3 主路径已经支持多飞，但前台 spill 仍是同步 temp IO

当前最关键的几处行为是：

- 前台 dirty victim spill 仍在主流程里同步执行 `temp.write_block(...)`
- worker 线程数量固定为 `temp_slots`
- worker 会在 slot 预算内并发推进多个 temp 操作

因此当前现状更接近：

- `temp` 既允许堆多份，也允许多飞推进
- 但前台 spill 仍会把部分 temp 成本同步压在 miss 主路径上

## 1.4 `file temp` 和调度瓶颈还没被拆开

现在如果连续读写性能低，很难第一时间判断瓶颈到底在：

- 文件系统 temp IO 本身
- 还是 cache 左侧 / temp 调度模型

因为虽然现在已经有：

- `memory temp`
- temp 并发配置
- temp 并发峰值观测

但前台 spill、自身锁竞争、backend 成本这几类因素仍然可能混在一起。

## 2. 本轮目标

本轮只收 `cache temp` 自身，不顺手扩大战场。

固定目标如下：

1. 正式支持 `temp backend = memory | file`
2. 正式支持多个 temp 操作同时 in-flight
3. 让配置里的单个 `temp` 数量，同时落成：
   - temp block 存在上限
   - temp 操作并发上限
4. 保持前台不从 `temp` 直接 rehydrate
5. 保持 spilled dirty block 再次被前台碰到时统一按 `wait-for-flush`
6. 保持当前 cache 的 block 语义、dirty 语义和右侧一致性语义不变
7. 明确固定 `2Q` 淘汰边界：
   - clean block 直接离开 resident
   - 不创建 temp
   - 只有 dirty eviction 才进入 temp
8. 为后续性能优化提供可量化的 temp 并发观测口径

## 3. 当前不纳入本轮的内容

本轮明确不纳入：

- resident / 2Q 淘汰策略重做
- `read-before-write` 策略调整
- `NetworkMedia` / `DiskSession` / 业务层协议调整
- 正式 benchmark 框架选型
- “把 temp 完整设计成另一套缓存层”

也就是说，这一轮只收：

- `temp` 介质抽象
- `temp` 数量语义收口
- `temp` 并发推进模型
- 去掉前台 rehydrate
- 对应测试与观测

## 3.1 和开发原则的对应

### 极简核心原则

- 本轮不把 `temp` 扩成第二层缓存
- 只收成 writeback staging
- backend 也只固定支持 `memory | file`

### 激进更新原则

- 当前 `temp -> resident rehydrate` 已经把职责带偏
- 这轮直接切掉，不保留“双轨并存”的长期过渡口径

### 单一真实来源原则

- resident 仍是前台命中的唯一直接服务层
- `temp` 只负责 dirty snapshot 的暂存与 flush
- spilled dirty 再次被碰到时，不再把 `temp` 当第二个前台数据源

### 边界闸口原则

- `temp` 的进入条件固定收口在 dirty 路径
- `2Q` 淘汰 clean block 时直接丢弃，不进 `temp`
- spilled dirty touched 的处理也统一收口为 `wait-for-flush`

### 结构重构与层次依赖原则

- `temp` backend、状态表达、执行推进应拆成稳定子组件
- 不再把 backend 细节、前台裁决和 worker 推进长期揉在一处

### 删除优先原则

- 删除前台 `rehydrate from temp`、相关活动状态和隐式幽灵队列语义
- 不为历史行为保留新的兼容壳

### 测试覆盖原则

- 这轮同时补 backend 等价、多飞、`wait-for-flush` 和 clean eviction 不进 `temp` 的测试

### 文档跟随实现原则

- 正式文档后续要同步把 `temp` 收成 writeback staging
- 不再继续保留“temp 也是前台回读来源”的旧描述

## 4. 设计判断

## 4.1 先把 temp 看成“中间层”而不是“文件实现”

建议正式把 `temp` 看成一个 block-oriented writeback staging backend。

它的上层职责不变：

- 保存 dirty snapshot
- 提供 worker flush 前读取
- 在 flush 成功后删除
- dirty eviction 的块级暂存

它明确也只服务 dirty 路径：

- `2Q` clean eviction 不创建 `temp`
- clean block 离开 resident 时直接丢弃
- `temp` 不承接 clean block 的保留或回读

它明确不再负责：

- 给前台读路径提供 rehydrate 数据源
- 给前台写 miss 提供 rehydrate 数据源

但它的底层实现不应再默认只有文件。

建议收成两类实现：

- `FileTempStore`
- `MemoryTempStore`

上层统一接口保持最小化：

- `write_block(block_index, data)`
- `read_block(block_index, buffer)`
- `remove_block(block_index)`

其中 `read_block(...)` 只保留给 worker flush 等内部路径使用，不再作为前台 rehydrate 的能力入口。

这样可以先把 backend 切开，同时把 `temp` 的职责重新收回到 writeback staging。

## 4.2 `temp` 数量应同时代表容量和并发

这里不建议再拆成两个独立配置项。

按当前 cache 模型，更合理的正式口径应是：

- 配置里的 `temp` 数量表示 temp slot 数
- 每个 temp block 占一个 slot
- 每个正在推进的 temp 操作也占一个 slot
- 系统不应长期出现：
  - `3` 个 temp 操作在飞
  - 但却同时保留 `5` 份 temp 文件/块

也就是说：

- `temp` 数量不是两个预算
- 而是一个统一预算
- 只是当前实现没有把这个统一预算真正兑现成多飞能力

如果这点不收住，就会持续出现这种错觉：

- 配了 `temp=64`
- 但运行上依然像 `temp=1`

## 4.3 并发问题的关键不只是“多 worker”

这里只加多个 worker 线程还不够。

更关键的是：

- 当前前台 spill 还在主流程里同步做 temp IO
- 其中一部分 temp IO 还是在强共享状态裁决的上下文里发生

因此真正需要收的是：

- temp IO 不要在“大状态锁 + 业务裁决”里长时间执行
- 要先 reservation，再锁外做 temp IO，再 finalize
- 同时用同一个 `temp` 数量预算控制前台与后台的 temp 操作总量

也就是说：

- “多飞”不是单纯多开线程
- 而是要有一个正式的 temp concurrency model

## 5. 建议配置口径

建议把当前配置项正式收成：

- `temp_backend`
  - `memory`
  - `file`
- `temp_slots`
  - 统一的 temp 数量
  - 同时表示：
    - 最多允许存在多少个 temp block
    - 最多允许并发推进多少个 temp 操作
- `temp_dir`
  - 仅 `file` backend 使用

## 5.1 关于命名

建议正式把 `temp_max_files` 改名。

原因很简单：

- `memory temp` 下已经没有“files”
- 继续保留旧名会让正式语义长期漂移

建议正式名优先用：

- `temp_slots`

如果考虑短期兼容旧调用面，可以临时做一层兼容映射，但正式文档和正式结构上应改成 block-oriented 命名。

## 6. 建议状态模型

当前 `active_temp_blocks: HashSet<u64>` 太粗，只够表达：

- 这个块当前有 temp 相关操作在跑

但不够表达：

- 现在跑的是 `snapshot write`
- 还是 `flush`

建议升级为更明确的活动表，例如：

```text
active_temp_ops: HashMap<u64, TempOpKind>

TempOpKind:
  SnapshotWrite
  Flush
```

同时增加明确的运行态观念：

- `temp_live_count`
- `temp_in_flight_count`
- 统一受 `temp_slots` 约束

这样才能同时保证：

- 同一块不会被重复推进
- 多个不同块允许并发
- 前台和后台共享同一个 temp slot 预算
- temp 已存在数量和 temp 正在推进数量不会长期脱钩

这里刻意不再保留 `Rehydrate` 这一类 temp 活动状态，因为目标模型里前台不再从 `temp` 回读。

## 7. 建议执行模型

## 7.0 `2Q` clean eviction 固定边界

`2Q` 淘汰 clean block 时，固定行为就是：

1. 直接从 resident 移除
2. 不申请 `temp slot`
3. 不写 `temp`
4. 不保留“以后也许要回读”的中间副本

只有下面两类 dirty 路径，才允许消耗 `temp` 资源：

- 前台 dirty victim spill
- 后台 resident dirty snapshot / flush

这条边界必须固定写死，否则 `temp` 会再次从 writeback staging 漂成泛化的第二层缓存。

## 7.1 前台 dirty spill

当前前台 miss 需要挤出 resident slot 时，如果 victim 是 dirty block，会立刻做 temp spill。

这条路径建议改成：

1. 锁内做 victim 选择和 reservation
2. 把需要写入 temp 的块数据克隆出来
3. 锁外执行 `temp.write_block(...)`
4. 成功后回锁 finalize
5. 失败则回锁 rollback reservation

这条改动的意义不是“异步化一切”，而是：

- 不让 temp IO 长时间卡在状态裁决里
- 不把共享状态锁和 temp 介质成本绑死
- 让一个 temp slot 真正能变成一个可推进的活跃单元

## 7.2 worker flush

当前 worker 已经是 `temp_slots` 个线程并发推进。

这里更需要强调的是：

- 并发上限是 `temp_slots`
- flush / snapshot / delete 都受同一套 slot 预算控制
- 状态必须可回收

## 7.3 worker snapshot

后台定期 scan 产生的 resident dirty snapshot，也应服从同一个 temp slot 预算。

也就是说：

- 前台 spill
- 后台 snapshot
- 后台 flush

这些 temp 操作不应各自偷偷开并发，而应统一受控。

## 7.4 spilled dirty touched 的当前语义

当前代码里，spilled dirty block 再次被读/写碰到时，固定语义为：

1. spilled dirty block 被前台读/写再次碰到
2. 不再从 `temp` 把整块读回 resident
3. 该请求改为等待这个 spilled dirty block flush 到右侧完成
4. flush 完成后，再按普通 miss 语义从右侧加载

也就是说，计划层已经收成：

- `WaitForFlush`

这条调整的意义是：

- `temp` 不再承担第二层脏块缓存职责
- `resident` 仍是唯一直接服务前台命中的层
- `temp` 保持 writeback staging queue 定位

代价也很明确：

- 某个刚 spill 的 dirty block 如果立刻又被碰到，会比普通 hit 更慢
- 因为它要等 flush 完成后再按普通 miss 重建

但这是这版设计主动接受的取舍，用来换取：

- 更清晰的职责边界
- 更简单的状态机
- 更容易做对的 temp 多飞

## 8. 建议模块结构

建议保持最小重构，不额外发明过多层次。

推荐方向：

```text
cache/src/temp/
  mod.rs
  backend.rs
  file.rs
  memory.rs
```

其中：

- `mod.rs`
  - 对外统一 `TempStore`
- `backend.rs`
  - backend enum / 统一接口定义
- `file.rs`
  - 文件实现
- `memory.rs`
  - 内存实现

如果本轮不想先拆目录，也至少要先把：

- backend 抽象
- file 实现
- memory 实现

从当前单文件里逻辑拆开。

## 9. 建议新增观测

为了证明“temp 上限不再是摆设”，建议在现有 `PerfReport` 基础上补：

- `peak_temp_in_flight`
- `peak_temp_live`
- `temp_snapshot_write_ops`
- `temp_flush_ops`
- `spilled_dirty_wait_count`
- `spilled_dirty_wait_time`
- 各类 temp 操作总时长

至少要能回答：

- 当前真的有没有多个 temp 操作同时在跑
- 当前 temp 存在数量和 temp 推进数量有没有基本对齐
- 多飞的是 snapshot 还是 flush
- spilled dirty 再次被碰到时，是不是已经收成 wait-for-flush
- `memory temp` 和 `file temp` 的差异主要在 backend 还是在调度

## 10. 建议测试场景

## 10.1 语义等价测试

先保证两种 backend 在正确性上等价：

- `file temp` 现有测试继续通过
- `memory temp` 跑同一组核心 invariant 测试也通过

## 10.2 `temp` 数量不再只表现为积压深度

受控时延下，配置：

- `temp_slots = 4`

应能观测到：

- `peak_temp_in_flight >= 2`
- 最好达到 `>= 4`

否则说明虽然配置加了，执行并发仍然不够。

## 10.3 前台 spill 不再把共享裁决完全绑死

建议补一组压力测试，验证：

- 多个不同块同时触发 dirty spill
- temp backend 人为加固定 delay
- 其他不相关 resident hit 仍能继续前进

这条不过，说明 temp IO 仍然和左侧强耦合。

## 10.4 file vs memory 对照测试

建议至少补两组对照：

- 同样的 `temp_slots`
- backend 分别为 `memory` 与 `file`

重点看：

- 总耗时
- `peak_temp_in_flight`
- `peak_temp_live`
- `wait_temp_slot_time`

如果 `memory` 和 `file` 都慢，问题主要在调度。

如果 `memory` 明显快、`file` 明显慢，问题主要在 backend 成本。

## 10.5 spilled dirty touched 保持 wait-for-flush

建议补一组语义测试，明确验证：

- 某 dirty block 已经 spill 到 `temp`
- 该块再次被前台读/写碰到
- 前台不会触发 `temp -> resident` 回读
- 而是等待 flush 完成
- flush 完成后再从右侧按普通 miss 加载

这条不过，就说明 `temp` 还没有真正保持住 writeback staging 角色。

## 10.6 clean eviction 不进 `temp`

建议单独补一组边界测试，明确验证：

- `2Q` 淘汰的是 clean block
- resident 会直接释放该块
- 不申请 `temp slot`
- 不产生 `temp write`
- 不留下任何可回读的 `temp` 痕迹

这条测试的目的，是把 `temp` 只服务 dirty 路径这条边界固定住。

## 11. 验收口径

本轮至少应做到：

1. 配置层已正式支持 `temp_backend`
2. 配置层已正式把 `temp` 数量收成统一 `temp slot` 语义
3. `memory temp` 与 `file temp` 都共享同一套 `temp slot` 语义
4. `2Q` clean eviction 已明确固定为直接丢弃，不进入 `temp`
5. 前台已不再从 `temp` rehydrate
6. spilled dirty touched 已正式收成 `wait-for-flush`
7. `memory temp` 与 `file temp` 都能通过核心正确性测试
8. 受控测试下能稳定观测到多个 temp 操作同时 in-flight
9. `PerfReport` 能量化 temp 并发峰值、temp 存活峰值和主要 temp 操作类型

如果做完后仍然只能稳定观测到：

- `peak_temp_in_flight == 1`

那就说明这版设计还没有真正收住问题。

## 12. 建议执行顺序

建议按下面顺序推进：

1. 先改配置语义
2. 再抽 `temp backend`
3. 再继续收紧 `temp slot` 语义周边表述
4. 再删掉前台 `rehydrate from temp` 的历史描述
5. 保持 spilled dirty touched 为 `wait-for-flush`
6. 再改前台 spill 的 reservation / unlock / finalize 路径
7. 再改 worker 的多飞推进
8. 最后补 temp 并发观测和性能回归测试

## 13. 当前结论

当前 `cache temp` 的主要问题，不是“能不能存多块”，而是：

- 配置里的 `temp` 数量，是否真的会落成同等规模的活跃推进能力
- `temp` 是否还在偷偷承担第二层脏块缓存职责
- 是否把 temp backend 成本和 cache 左侧裁决解耦

因此这次最该收的，不是再把配置名或并发模型重做一遍，而是同时收住三件事：

- backend 类型
- 统一的 `temp slot` 语义
- 去掉前台 rehydrate 的旧描述，让 `temp` 稳定在 writeback staging
- 让这个 slot 语义真正落到执行模型上

只有这三件事一起收住，`temp` 才不会继续停留在“语义已经收住、但文档和认知还没跟上”的状态。
