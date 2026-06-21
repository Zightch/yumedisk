# cache cold write v1 草案

## 1. 背景

当前 `cache` 已经把 `temp v3` 的一致性窗口收住：

- `spilled_dirty(Alive)` 命中时
  - `read miss` 直接从 `temp` 取数，不装 `resident`
  - `write miss` 从 `temp` 取完整块，装 `resident` 后再 patch
- `DeadPendingDelete`
  - 新请求不再命中
  - 旧 reader 允许继续完成

当前剩余主问题集中在 `cold write miss`，尤其是顺序写。

现状基线仍然是：

- 非 `temp hit` 的 `write miss`
  - 先 remote read 整块
  - 再 patch

这会导致两个问题：

1. 顺序写首次命中某块时，哪怕很快就会被后续写补满整块，第一笔仍然已经发生 `read-before-write`
2. 单独加“冷写直接发远端”的旁路，会引入本地已接受写、但远端尚未完成期间的读写不一致窗口

## 2. 目标

本草案只解决一个主问题：

- 降低顺序 `cold write miss` 的 `read-before-write` 放大

同时保持下面两条不被打破：

- 写一旦被本地 cache 接受，前台读不能再直接看到旧远端块
- `cache` 右侧仍然只做整块 `read_at/write_at`

## 3. 非目标

这版不追求：

- 写返回即远端持久化
- 引入 WAL / 块版本号 / 崩溃恢复
- 把 `temp` 改成普通前台缓存层
- 为热点写重做当前 `resident` 主模型

## 4. 核心思路

在当前 `resident miss + write` 前面增加一层 `pre_write`，用来承接“还不值得立刻 remote read”的冷写块。

但这里要明确一个口径：

- `pre_write` 虽然叫前写层
- 逻辑上仍然在 touched-block 计算之后

原因很简单：

- 它本身就是按 `cache block size` 合并
- 不可能绕过逻辑块映射

所以正式主线应理解为：

```text
write request
  -> touched block 计算
  -> resident / temp / pre_write 裁决
  -> 必要时转 authoritative temp
  -> worker flush
```

## 5. 三层状态边界

本方案把本地权威块严格收成三层：

- `resident`
  - 热路径主承载层
  - 负责 `2Q`、dirty、pending patch
- `pre_write`
  - 只承接 `resident miss + authoritative temp miss` 的冷写块
  - 允许块尚未形成完整远端基底
- `authoritative temp`
  - 已经是完整块
  - 可直接参与当前 `temp v3` 的前台 miss 和后台 flush

固定不变量：

- 同一块任一时刻只能有一个本地权威来源
- 不允许同一块同时存在于：
  - `resident`
  - `pre_write`
  - `authoritative temp`

`DeadPendingDelete` 不再算权威来源。

## 6. `pre_write` 元素模型

`pre_write` 按逻辑块索引建元素。

例如：

- 第一笔写 `offset=0 len=16KiB`
- 第二笔写 `offset=16KiB len=16KiB`
- 在 `block_size=32KiB` 下
- 它们属于同一个 `pre_write` 元素

每个元素最少需要保存：

- `block_index`
- `block_size` 长度的 staging buffer
- 已覆盖区间集合
- `first_write_at`
- `last_update_at`
- 当前是否正在：
  - 被前台读物化
  - 被周期清空
  - 被提升到 `temp`

这层的元素计数口径按“块个数”算，不按原始写请求条数算。

## 7. 前台写路径

单块写入时，顺序固定为：

1. 先查 `resident`
2. 再查 `authoritative temp`
3. 都 miss 才进入 `pre_write`

具体语义如下。

### 7.1 `resident hit`

- 直接 patch `resident`
- 不进入 `pre_write`

### 7.2 `authoritative temp hit`

- 沿用当前 `temp v3`
- 从 `temp` 取完整块
- 装入 `resident`
- patch

### 7.3 `resident miss + temp miss`

- 直接写入 `pre_write`
- 不立刻 remote read

如果写入后该 `pre_write` 元素覆盖范围已满整块：

- 触发 `pre_write -> authoritative temp` 提升
- 进入当前 `temp v3` 权威语义
- 后续前台 miss 可按现有 `temp hit` 规则处理

这里的关键约束是：

- 在 `temp` 真正接过权威之前
- 该块仍然由 `pre_write` 持有权威
- 不能出现“`pre_write` 已删，但 `temp` 还没建立”的空窗

## 8. 前台读路径

读路径保持“先拿基底、再做覆盖”的口径。

单块读的顺序应理解为：

1. 先查 `resident`
2. 再查 `authoritative temp`
3. 还没有时，再走 remote read
4. 如果该块命中 `pre_write`
   - 用 `pre_write` 里的覆盖区间修改本次整块视图
   - 然后把整块放入 `resident`
   - 从 `pre_write` 删除该块
5. 再从最终整块视图裁切本次请求字节返回给主机

这里的重点是：

- `pre_write` 只保存局部写覆盖
- 所以只要读碰到它，就要拿到一份完整块视图
- 完整块视图形成后，这块就不再适合继续留在 `pre_write`

因此这版固定规则为：

- 读一旦触发了 `pre_write` 覆盖
- 对应块必须转入 `resident`
- 对应 `pre_write` 元素必须删除

## 9. 周期清空

这版不采用“等全局读写空闲后再清”的口径。

原因是：

- 持续顺序写下，系统可能长期不空闲
- `pre_write` 会无限堆积

因此正式建议是：

- worker 每 `100ms` 起一轮
- 只处理“到龄”的 `pre_write` 元素
- 不要求全局空闲
- 若同块当前正被前台读写或正处于提升中，则跳过本轮

对单个到龄元素，处理规则如下。

### 9.1 已经完整覆盖整块

这类块原则上应该在前台写入时就尽快提升到 `authoritative temp`。

若周期扫到时仍未完成提升：

- 继续完成 `pre_write -> temp`
- 不走 remote read

### 9.2 仍是不完整块

这类块按“补完整块后转 temp”处理：

1. remote read 整块
2. 应用 `pre_write` 覆盖
3. 生成完整块 snapshot
4. 写入 `authoritative temp`
5. 删除 `pre_write`
6. 不安装 `resident`

这里故意不进 `resident`，目的是：

- 继续避免顺序冷链把 `resident` 污染成一次性块仓库

## 10. 与 `resident` 的关系

理想不变量是：

- `pre_write` 和 `resident` 不重叠

但实现上仍要吸收竞态：

- 某块可能在 `pre_write` 清空过程中，被前台读先一步物化进 `resident`

因此 worker 侧要允许一个保底分支：

- 若准备清空某个 `pre_write` 元素时，发现该块已进入 `resident`
- 则直接把 `pre_write` 覆盖 patch 进 `resident`
- 然后删除 `pre_write`

这条分支主要用于吸收并发，不应该成为常态路径。

## 11. 与 `temp v3` 的关系

本方案不重新发明第二套发送链，而是明确复用当前 `temp v3`：

- `pre_write` 满整块
  - 直接转 `authoritative temp`
- `pre_write` 到龄但不完整
  - `remote read + overlay`
  - 再转 `authoritative temp`
- 进入 `authoritative temp` 后
  - 继续走现有：
    - `Alive`
    - `DeadPendingDelete`
    - reader token
    - flush / retry / delete

也就是说，`pre_write` 只解决“何时值得形成完整块”，不接管后续 `temp` 生命周期。

## 12. 为什么这版能改善顺序冷写

以 `block_size=32KiB` 为例：

- 第一笔写块前半 `16KiB`
- 第二笔很快写块后半 `16KiB`

当前实现里：

- 第一笔就已经 remote read 整块

本草案里：

- 第一笔先落 `pre_write`
- 第二笔合并进同一个块元素
- 合并满整块后直接转 `temp`
- 整个过程中不需要先读远端基底

因此它针对的不是“热点重写”，而正是当前最伤的“顺序冷写逐步补满块”。

## 13. 必须明确的额外约束

这版若继续推进，至少还要把下面几条一起定死：

### 13.1 `pre_write` 上限

必须有独立预算，至少要限制其一：

- 元素个数
- 总字节数

否则大范围冷写会把内存直接顶爆。

### 13.2 调度优先级

`pre_write` 的提升与清空，不能反向饿死现有 `temp` flush。

建议固定优先级为：

1. 先 flush 已存在 `authoritative temp`
2. 再 delete retired temp
3. 再处理到龄 `pre_write`
4. 最后才为 resident dirty 新建 snapshot

### 13.3 锁与异步点

必须继续保持：

- 锁内只做状态裁决
- remote read / temp write / remote write 都在锁外

避免把 `pre_write` 又做成新一层大锁。

## 14. v1 推荐实现顺序

建议按下面顺序推进，而不是零散打补丁：

1. 先补 `pre_write` 状态表与不变量
2. 再接前台 `write miss -> pre_write`
3. 再接前台 `read + pre_write overlay -> resident`
4. 再接 `pre_write -> temp` 的满块提升
5. 最后接 `100ms` 周期清空不完整块

## 15. 当前仍待讨论的点

这版草案先把主模型收住，但还有几个点需要后续定案：

- `pre_write` 的配置名是否单独暴露
- 满整块后的 `pre_write -> temp` 是前台同步完成，还是交给专门 worker 完成
- `pre_write` 上限满时，新的冷写块是阻塞、旁路、还是强制提前清空旧元素
- 是否需要单独的 `pre_write` 观测指标：
  - 元素数峰值
  - 满块合并命中次数
  - 到龄清空次数
  - 触发 remote base materialize 的次数

## 16. 一句话结论

这版 `cold write v1` 的本质不是“整块特判快路”，而是：

- 为 `resident miss + write` 增加一个按块合并的冷写权威层
- 让顺序写有机会在本地先补满整块
- 只有在读触发、到龄清空或确实需要完整块时，才去拿远端基底
