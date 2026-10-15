# 网络层 `At payload` 压缩策略草案

## 0. 背景

本文件是对 `docs/tmp/network-readat-compression.md` 的后续方案化整理，但它讨论的不是单独的 `ReadAt`，而是整个 `At payload` 数据面的压缩策略。

前一份文档已经确认两件事：

- 当前链路上的压缩逻辑本身是生效的
- 真正需要讨论的是压缩策略，而不是“有没有走压缩路径”

当前最值得推进的方向有三类：

- 更高等级的 `zstd`
- `DEFLATE` 家族，尤其是 `flate`
- 面向结构块的分块压缩，例如 `4KiB` 或 `8KiB chunked flate`

本文件讨论的不是当前实现有没有问题，而是下一阶段应当如何为整个 `At payload` 数据面引入新的候选算法与策略。

## 0.1 作用域

这里的“`At payload` 数据面”包含两条对称逻辑：

- 服务端发给客户端的 `ReadAt response`
- 客户端发给服务端的 `WriteAt request`

两边当前都共享同一套压缩码语义：

- `raw`
- `solid-byte`
- `zstd`

因此后续如果引入：

- 更高等级 `zstd`
- `chunked-flate`
- 新的压缩码

原则上都不应只按 `ReadAt` 思考，而应按“发送端如何为 `At payload` 选编码，接收端如何按同一压缩码解码”来设计。

## 1. 目标

目标是让共享数据面的 `At payload` 压缩策略在以下两个维度上更合理：

- 对当前 `zstd-1/3` 压不动、但实际上可压的结构块，显著降低 wire bytes
- 在不同负载状态下，避免为了追求更低 wire bytes 而把 CPU 抖动放大到不可接受

这里的“更合理”不等于“每次都找到理论最优压缩结果”，而是：

- 在常见路径上足够便宜
- 在大块和结构块上有更好的上限
- 在协议上保留后续继续调参的空间

这里的“常见路径”同时包括：

- 服务端对 `ReadAt` 响应体的编码
- 客户端对 `WriteAt` 请求体的编码

## 2. 非目标

这一轮不以以下事项为目标：

- 不把 `gzip` 容器作为协议首选编码
- 不在每次请求上把全部候选算法都真压一遍再选最优
- 不把 `cache` 命中/未命中策略和网络层压缩策略混为一体
- 不先做复杂自适应学习器，再补基础 benchmark

## 3. 当前建议的长度分段

当前可以先接受 `32KiB` 作为一个明显分界点，但不建议把“进入某个区间后把所有候选都全量试压”直接放到线上路径。

建议的首版长度分段如下：

- `len < 1KiB`
  - 只考虑 `raw` / `solid-byte`
  - 这一段通用压缩的固定开销通常不划算
- `1KiB <= len < 4KiB`
  - 低压缩档候选：`zstd-fast`
  - 高网络压力时可升级到 `zstd-default`
- `4KiB <= len < 32KiB`
  - 默认候选：`zstd-default`
  - 只有在网络明显更贵时，才考虑升级到更高等级
- `len >= 32KiB`
  - 候选集可以扩展到：
  - `zstd-default`
  - `zstd-high`
  - `chunked-flate`

这里的关键点不是区间本身，而是：

- 小块路径尽量便宜
- 大块路径才允许更重的算法
- 结构块才值得引入 chunked 路径

这些分段对两侧都应成立：

- 对服务端，影响 `ReadAt response` 的编码决策
- 对客户端，影响 `WriteAt request` 的编码决策

## 4. 候选策略不应是“每次全量赛马”

`>= 32KiB` 时，如果每个请求都真的执行：

- 整段 `zstd-3`
- 整段 `zstd-10`
- `4KiB chunked flate`
- `8KiB chunked flate`

再从中选最优，那么：

- 编码 CPU 会成倍增长
- 高并发下波动会很大
- tail latency 很容易变差

因此更合理的路径是：

- 先按长度分段缩小候选集
- 再按系统状态选择 `cpu` / `balanced` / `network` 档
- 最后只对大块做一次便宜的样本判断，决定是否进入 chunked 路径

## 5. 动态模式建议

### 5.1 建议引入三档模式

建议把动态决策先抽象成三档，而不是直接做“每请求自适应最优”：

- `cpu`
  - 优先控制压缩 CPU
  - 倾向 `raw` / `solid-byte` / `zstd-fast` / `zstd-default`
- `balanced`
  - 默认档
  - 中等块优先 `zstd-default`
  - 大块只在明显值得时进入高等级或 chunked 路径
- `network`
  - 优先降低 wire bytes
  - 大块允许进入 `zstd-high` 或 `chunked-flate`

### 5.2 动态模式不建议只看 `ops/s`

“当前窗口内读写操作数量/秒”可以作为辅助信号，但不应作为主判断依据。

更值得看的指标是：

- `encode_us_per_kib_ema`
- `send_block_us_per_kib_ema`
- `request_rtt_ema`
- `data_plane_in_flight`
- `recent_wire_bytes_per_sec`

更直白地说：

- 如果压缩 CPU 已经比网络节省出来的时间更贵，就应偏 `cpu`
- 如果发送等待、RTT、排队时间明显更贵，就应偏 `network`

这里的“发送等待”要按发送端分别理解：

- `ReadAt response` 看服务端发送侧
- `WriteAt request` 看客户端发送侧

### 5.3 可以先用很粗的阈值

首版不必追求精确公式，可以先用简单阈值驱动：

- 当 `send_block_us_per_kib_ema` 明显高于 `encode_us_per_kib_ema` 时，进入 `network`
- 当 `encode_us_per_kib_ema` 明显高于 `send_block_us_per_kib_ema` 时，进入 `cpu`
- 中间区域保持 `balanced`

阈值建议在 benchmark 和实际联调后再定，不建议现在拍死到协议或配置文件里。

## 6. 大块路径的样本判断

### 6.1 目标

大块路径需要一个便宜的 classifier，用来判断：

- 继续走整段 `zstd`
- 还是切到 `chunked-flate`

### 6.2 便宜样本建议

建议只看前 `4KiB` 或前 `8KiB` 样本，不要对整段做多轮真压。

样本上可以先收这些廉价特征：

- 是否为 `solid-byte`
- `4-byte word` 重复率
- 连续 run 的比例
- distinct `4-byte word` 数量
- 简化后的 entropy proxy

如果样本表现出强表结构、强局部模式、但不是纯重复块，则更值得尝试 `chunked-flate`。

这类判断正好对应当前抓包里看到的 FAT / bitmap / cluster table 一类 payload。

这类 payload 不只可能出现在 `ReadAt` 响应里，也同样可能出现在客户端回写元数据、目录项或文件系统结构时的 `WriteAt` 请求里。

## 7. 协议压缩码表建议

### 7.1 当前现状

当前已占用的压缩码是：

- `0`: `raw`
- `1`: `zstd-1`
- `2`: `zstd-3`
- `255`: `solid-byte`

### 7.2 建议的扩展方向

协议码表更适合表达“编码族和版本”，不适合表达过多调参细节。

因此建议的扩展方向是：

- `3`: `zstd-high-v1`
  - 当前实现可以先落在 `zstd-10`
  - 如果后续 benchmark 证明 `7` 或 `8` 更合适，再讨论是否保留语义或重新编号
- `4`: `chunked-flate-v1`
  - body 里带 chunk 几何信息
  - 初版可允许 `4KiB` / `8KiB`

不建议一开始就把：

- `4`: `chunked-flate-4KiB`
- `5`: `chunked-flate-8KiB`

这样硬拆成两个独立编码。

码表一旦扩展，约束对象是整个 `At payload` 数据面：

- 服务端编码 `ReadAt response`
- 客户端编码 `WriteAt request`
- 两边都要支持对应解码

## 8. `4KiB` 与 `8KiB chunked flate` 是否都应纳入候选

### 8.1 结论

建议：

- `8KiB chunked flate` 要纳入 benchmark 候选
- 但不建议第一版就单独占一个独立压缩码

更合理的做法是：

- 先定义一个 `chunked-flate-v1`
- chunk size 放在 body header 里
- 初版允许的 chunk size 只有 `4KiB` 和 `8KiB`

### 8.2 为什么 `8KiB` 值得 benchmark

`8KiB` 很可能在以下场景比 `4KiB` 更平衡：

- 局部结构明显，但 `4KiB` 太碎
- 较高 RTT 场景，希望减少块头与块数
- 编码器重置次数过多时，`4KiB` 的状态损耗偏高

也就是说，`8KiB` 不是“没必要”，而是：

- 它很可能是有效候选
- 但它更像一个 chunk geometry 参数，而不是一个单独的协议家族

### 8.3 为什么不建议单独占码

如果把 `4KiB` 和 `8KiB` 直接拆成两个压缩码，会有几个问题：

- 码表被几何参数稀释
- 发送端策略和解码端分支都更碎
- 后续若想试 `16KiB`，又要继续扩码
- 配置项和压缩开关说明也会更复杂

因此，除非后续证明：

- 固定 `4KiB` 与固定 `8KiB` 的 decode fast-path 差异显著
- 且 body 头里的 chunk-size 分支确实成为热路径负担

否则不建议为 `8KiB` 单独分配一个新码。

## 9. `chunked-flate-v1` 的建议格式

这里先给一个方向，不作为最终协议冻结稿。

建议外层仍然只占一个 `compress` 码，body 自描述：

- `version`
- `chunk_size_bytes`
- `chunk_count`
- 每块的 `encoded_len`
- 块数据序列

块级建议允许 `raw fallback`，原因很简单：

- 某些块即使落在 chunked 路径里，也可能并不值得压
- 如果不允许块级 `raw fallback`，会出现“整体值得 chunked，但个别块压完变大”的情况

这里的“块级 mixed”不等于现有一次响应里多个顶层 `compress` 码混用，而是：

- 仍然只有一个顶层 `compress=chunked-flate-v1`
- 只是它的内部块描述允许“压缩块”和“原文块”并存

这套格式如果进入协议，也应同时服务于：

- `ReadAt response` body
- `WriteAt request` body

## 10. 建议的 benchmark 矩阵

### 10.1 payload 类别

- 零块
- 纯重复块
- FAT / bitmap / cluster table / allocation map
- 目录项、元数据块
- 一般文件数据
- 高熵近随机数据

### 10.2 长度

- `1KiB`
- `2KiB`
- `4KiB`
- `8KiB`
- `16KiB`
- `32KiB`
- `60KiB`

### 10.3 候选算法

- `raw`
- `solid-byte`
- `zstd-1`
- `zstd-3`
- `zstd-high`
- 整段 `flate`
- `4KiB chunked flate`
- `8KiB chunked flate`

### 10.4 指标

- 压缩后字节数
- 编码 CPU
- 解码 CPU
- 每 KiB 编码时间
- 每 KiB 解码时间
- 请求总 wall time
- 网络发送等待时间
- 首次 miss 额外延迟

## 11. 建议的实现顺序

### P0. benchmark 先行

先做离线和半实网 benchmark，把：

- `zstd-high`
- `4KiB chunked flate`
- `8KiB chunked flate`

三者的收益区间看清楚。

### P1. 先引入手动 profile

先不要直接做 `auto`，先引入：

- `cpu`
- `balanced`
- `network`

三档手动策略。

这样可以先验证协议、实现复杂度和实际收益，不会把动态判断误差一并引入。

### P2. 再补 `auto`

当 benchmark 和联调日志积累足够后，再让 `auto` 在三档 profile 之间切换。

这样 `auto` 的职责只是“选档”，而不是“每次请求全算法试压”。

## 12. 当前建议结论

当前可以先固定以下决策约定：

- 接受 `32KiB` 作为一个明显分界点
- `>= 32KiB` 时应把 `zstd-high` 和 `chunked-flate` 纳入候选
- 但不建议线上路径对全部候选做全量赛马
- `8KiB chunked flate` 应纳入 benchmark
- 但第一版不建议给 `8KiB` 单独分配压缩码
- 更合理的第一版协议是：
  - `3`: `zstd-high-v1`
  - `4`: `chunked-flate-v1`

而且这套协议扩展应当从一开始就按“读写共用”设计，而不是先做成只服务 `ReadAt` 的单边方案。
  - `chunk_size` 作为 `chunked-flate-v1` body 参数，初版允许 `4KiB` / `8KiB`

如果下一步要继续推进，最值得先做的是：

- 补 benchmark 方案与脚本
- 给 `chunked-flate-v1` 画出精确 body layout
- 再决定 `zstd-high` 的实际级别是 `7`、`8` 还是 `10`
