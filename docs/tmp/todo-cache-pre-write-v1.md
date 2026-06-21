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
- 当前草案已经补到执行级口径：
  - `pre_write` 将作为独立 `cache/src/pre_write/` 目录落地
  - `pre_write`、`resident`、`temp catalog` 之间不允许直接散装改内部状态
  - 跨层 handoff 统一回到 orchestration / transitions
  - `pre_write_slots` 和 `pre_write_ttl` 已有拟定默认值与最小归一化规则
  - `debug snapshot`、观测项和最少测试场景已明确
- 当前仍未进入代码实现，正式文档也还未吸收 `pre_write`，因此本轮待办就是把这份执行级方案完整落地并同步文档。

## 工作内容

1. 新建 `cache/src/pre_write/` 目录并落最小骨架。
   - `mod.rs`
   - `entry.rs`
   - `catalog.rs`
   - `ranges.rs`
   - 先把类型边界、生命周期枚举、reservation 和 snapshot 结构收齐

2. 把 `CacheRuntimeState` 扩成正式四层组合。
   - `resident`
   - `pre_write`
   - `temp catalog`
   - `waiters`
   - 不保留“先临时挂字段、后面再挪目录”的中间态

3. 把前台 `write miss` 改接到 `pre_write`。
   - `resident hit` 和 `temp hit` 保持现有语义
   - 只有 `resident miss + authoritative temp miss` 进入 `pre_write`
   - 满整块后直接尝试 `pre_write -> temp`
   - `pre_write` 满时只对“新建元素”冷写执行最老元素强制排空

4. 把前台 `read miss` 改接 `pre_write` 物化路径。
   - 完整块直接物化
   - 不完整块 `remote read + overlay`
   - 物化后统一进入 `resident`
   - 对应 `pre_write` 元素完成 handoff 后删除

5. 把 worker、flush 和收尾链接到 `pre_write`。
   - worker 顺序更新为：
     - flush `Alive temp`
     - delete retired temp
     - drain expired `pre_write`
     - resident dirty snapshot
   - worker 一轮尽量推进全部超 `ttl` 元素
   - `flush_and_wait()`、`stop_requested`、`Drop` 统一复用同一条 `pre_write` drain 状态机

6. 补观测、测试和正式文档。
   - 新增 `pre_write` debug snapshot 与性能/计数观测项
   - 补齐执行级测试场景
   - 同步 `docs/projects/cache/` 和 `cache-SDK文档.md`
   - 完成后归档到 `docs/progress/`，当前 todo 只保留剩余实现项

## 开发原则约束

- 严格遵守 [development-principles.md](../development/development-principles.md) 和 [runtime-structure.md](../development/runtime-structure.md)。
- 本轮开始直接做代码实现，但必须严格按已收定的执行级方案落，不回退成边做边补口径。
- 不做“补丁堆历史包袱”式接入；`pre_write` 必须作为独立目录、独立层和独立状态机进入当前 cache orchestration。
- `pre_write`、touched、resident、temp 之间不允许直接跨层散装改内部状态；统一通过明确 API、数据链、控制链和 orchestration transition 提交。
- worker 必须保持当前统一结构：
  - 每次异步/定时触发，在一轮里尽量推进当前可做事项
  - 不在内部资源条件上原地等待
  - 遇阻塞按既定口径跳过或结束本轮
- 锁内只做状态裁决，锁外做 remote read、temp write、remote write 等 I/O。
- 当前待办文档只保留未完成项；完成内容完成后即时归档到 `docs/progress/`，不回填当前待办。
