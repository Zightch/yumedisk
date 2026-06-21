# cache pre write v1 todo

参考：

- 当前草案见 [cache-cold-write-v1.md](./cache-cold-write-v1.md)
- 进度归档入口见 [docs/progress/README.md](../progress/README.md)

## 目标要求

- 在当前 `cache` 的 `resident + temp v3` 基线上，引入 `pre_write` 层，专门承接 `resident miss + authoritative temp miss` 的冷写块。
- 降低顺序冷写的 `read-before-write` 放大，重点改善“逐步补满整块”的首次冷写路径。
- 保持当前 `temp v3` 已经收住的一致性边界，不引入“本地已接受写、前台读又能看到旧远端块”的窗口。
- 保持 `cache` 右侧仍然只处理整块 `read_at/write_at`，不新增右侧半块写协议。
- 保持当前 `cache` 的宽松并发口径：
  - `read hit` / `write hit` 不因无关 miss 或后台推进被全局拖住
  - worker 仍然是“能做就做，不能做就跳过”，不在内部资源条件上原地等待
- `pre_write` 的边界、状态机、配置、观测项和收尾行为在本轮内收完整，不留半个层次或散装旁路。

## 当前现状

- 当前正式 `cache` 文档已经收住：
  - `resident` 是前台热路径主承载层
  - `temp v3` 负责 authoritative temp、flush、reader token、`DeadPendingDelete` 等语义
  - 阻塞模型已经独立成文，明确了块级阻塞、resident 准入阻塞、temp 预算阻塞和 worker 跳过口径
- 当前代码尚未引入 `pre_write`：
  - 非 `temp hit` 的 `write miss` 仍然先 remote read 整块，再 patch
  - 顺序冷写逐步补满整块时，第一笔仍然会触发 `read-before-write`
- 当前已经讨论并收住的 `pre_write v1` 口径包括：
  - `pre_write` 在 touched 之后、resident/temp 裁决链中参与
  - 满整块时直接尝试 `pre_write -> temp`
  - 不完整块在到龄 drain、强制排空或读触发时才物化完整块
  - `first_write_at` 只增不重置，`ttl` 和“最老元素”判定都只看它
  - worker 每轮尽量处理全部超 `ttl` 元素，优先处理“完整待提升”块
  - `pre_write` 满只背压“新建元素”的冷写，不背压命中已有元素的合并写
  - 收尾路径需要强制 drain 全部 `pre_write`
- 这些口径目前仍主要停留在 `docs/tmp/cache-cold-write-v1.md` 草案，还没有落成执行级 `todo`，也还没有进入代码实现。

## 工作内容

1. 先把 `pre_write` 的执行级设计补齐并定名。
   - 明确模块边界、目录归属、状态机枚举和 orchestration 提交口
   - 明确 `pre_write` 不直接散装改 `resident` / `temp` 内部状态，所有跨层迁移统一回到 orchestration
   - 明确 `pre_write` 与 touched、resident、temp、worker、lifecycle 的接口面

2. 明确 `pre_write` 的配置项和运行约束。
   - 至少收住：
     - `pre_write_slots`
     - `pre_write_ttl`
   - 明确默认值、最小值、单位和合法化规则
   - 明确它们与现有：
     - `block_size`
     - `temp_slots`
     - `dirty_scan_interval`
     的协同关系

3. 明确 `pre_write` 的前台读写状态机和阻塞口径。
   - 写：
     - `resident hit`
     - `authoritative temp hit`
     - `resident miss + temp miss -> pre_write`
     - 满整块直提 `temp`
     - `pre_write` 满时最老元素强制排空
   - 读：
     - `pre_write` 完整块命中
     - `pre_write` 不完整块命中
     - 读触发物化后进入 `resident`
   - 阻塞：
     - 同块交接中只阻塞同块
     - `pre_write` 满只阻塞新元素准入
     - worker 不阻塞，只跳过或结束本轮

4. 明确 worker、flush 和收尾链的协作口径。
   - worker 周期内如何遍历全部超 `ttl` 元素
   - “完整待提升”与“不完整到龄块”的处理优先级
   - 与现有 worker 顺序的集成：
     - flush `Alive temp`
     - delete retired temp
     - drain expired `pre_write`
     - resident dirty snapshot
   - `flush_and_wait()`、`stop_requested`、`Drop` 路径如何强制 drain 全部 `pre_write`

5. 明确观测与测试要求。
   - 至少补齐：
     - `pre_write` 元素数峰值
     - 满块合并命中次数
     - 到龄 drain 次数
     - `read-before-write` 物化次数
     - `pre_write` 满触发的前台强制排空次数
     - 收尾路径 drain 全量 `pre_write` 的耗时
   - 先定义应新增的测试座子和关键场景，再进入代码实现

6. 在上述执行级设计收齐后，再开始代码实现，不在本子步骤内直接落代码。

## 开发原则约束

- 严格遵守 [development-principles.md](../development/development-principles.md) 和 [runtime-structure.md](../development/runtime-structure.md)。
- 本轮先收执行级 `todo` 和边界，不把 `pre_write` 代码实现与文档设计混在同一步。
- 不做“补丁堆历史包袱”式接入；`pre_write` 必须作为独立层和独立状态机进入当前 cache orchestration。
- `pre_write`、touched、resident、temp 之间不允许直接跨层散装改内部状态；统一通过明确 API、数据链、控制链和 orchestration transition 提交。
- worker 必须保持当前统一结构：
  - 每次异步/定时触发，在一轮里尽量推进当前可做事项
  - 不在内部资源条件上原地等待
  - 遇阻塞按既定口径跳过或结束本轮
- 锁内只做状态裁决，锁外做 remote read、temp write、remote write 等 I/O。
- 当前待办文档只保留未完成项；完成内容完成后即时归档到 `docs/progress/`，不回填当前待办。
