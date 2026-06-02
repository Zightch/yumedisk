# 网络层 `ReadAt` 压缩观察与评估草案

## 0. 背景

本文件只记录 2026-06-02 这一轮真实联调中，`gateway1 + storer1 + rust-cli` 的网络层 `ReadAt` 压缩行为、抓包口径和后续压缩策略评估方向。

它的关注点是：

- 共享数据面 `ReadAt` 响应在协议层到底有没有压缩
- TCP `1514` / `1480` 左右的大包，回到 transport frame 后分别属于什么内容
- 哪些 payload 被保留为 `raw`
- 这些 `raw` 是实现问题还是当前算法/级别的真实结果
- 后续应优先评估压缩分段策略还是算法选择

本文件不讨论 `cache` 自身性能结构，也不把“cache 是否命中”作为主问题，只在必要处记录它对网络请求尺寸的影响。

## 1. 测试环境

- 本机：
  - `server/tmp/gateway1/gateway.exe`
  - `server/tmp/storer1/storer.exe`
  - 后端文件：`server/tmp/storer1/disk.img`
- Win11：
  - `C:\Users\0\Desktop\rust-cli.exe`
  - 使用 `auth <addr> <claim_code> [target=<id>|<id>] [cache=<true|false>]`
- 抓包：
  - 本机管理员 `pktmon`
  - 端口：`9736`
  - 导出产物：
    - `tmp/rw-cache-false.clean.pcapng`
    - `tmp/rw-cache-true.clean.pcapng`

## 2. 观察口径

### 2.1 不能直接看单个 TCP 包内容

这轮最重要的口径是：

- `1514` / `1480` 左右的大包只是 TCP 分段现象
- 不能直接从单个 TCP 分片判断“是否压缩”
- 必须先把 TCP 分片拼回完整 transport frame，再判断：
  - 该 frame 是 `OpReadAt` 还是 `OpWriteAt`
  - 该 frame 的 `compress` 码是什么
  - 该 frame 的 payload 解码后是否与后端真实字节一致

### 2.2 离线复算口径

后续离线复算压缩收益时，固定只看纯 `At payload`，也就是：

- 只取 `disk.img[offset:offset+length]`
- 不带 `2` 字节 transport frame 长度头
- 不带 `24` 字节协议头
- 不带 `ReadAt` 响应体中的 `compress` 字节
- 不带请求侧 `offset/length` 业务头

## 3. 抓包结论

### 3.1 `rw + cache=false`

本轮在 Win11 管理员上直接对 `PhysicalDrive1` 做了三笔小读：

- 连续两次 `offset=2129920, length=4096`
- 一次 `offset=4096, length=4096`

重组后的关键 `ReadAt` 响应 frame 为：

- `reqid=199`
  - `offset=2129920, len=4096`
  - `compress=0`
  - 保留 `raw`
  - 响应 frame 总长度 `4123`
  - 对应 TCP 分片主体为 `1514 / 1514 / 1255`
- `reqid=200`
  - `offset=2129920, len=4096`
  - `compress=0`
  - 保留 `raw`
  - 响应 frame 总长度 `4123`
  - 对应 TCP 分片主体同样为 `1514 / 1514 / 1255`
- `reqid=201`
  - `offset=4096, len=4096`
  - `compress=255`
  - 走 `solid-byte`
  - 响应 frame 很小，不会形成连续多个 `1514` 左右大包

这说明：

- 那几个“几个 1480 左右的大包”在这轮里确实属于 `raw ReadAt` 响应 frame
- 但它们只是协议层最终选择了 `raw`
- 不能从“它长得像有规律结构”直接推导成“实现出错”

### 3.2 `rw + cache=true`

同样的人工小读，在 `cache=true` 下没有直接落成 `4KiB ReadAt`，而是被放大成更大的网络 `ReadAt`：

- `reqid=7`
  - 实际发出 `offset=2129920, len=32768`
  - `compress=0`
  - 保留 `raw`
  - 响应 frame 总长度 `32795`
  - 对应大量连续 `1514` 左右 TCP 分片，最后一个尾包约 `727`
- `reqid=168`
  - 实际发出 `offset=0, len=32768`
  - `compress=2`
  - 走 `zstd`
  - 响应很小，只占一个约 `1KiB` 级别包
- `reqid=179`
  - 再次发出 `offset=2129920, len=32768`
  - `compress=0`
  - 仍保留 `raw`

这说明：

- `cache=true` 会让逻辑小读放大成更大的网络 `ReadAt`
- 如果放大后的 payload 在当前压缩策略下压不动，就会形成更长的一串 `1514` 左右 TCP 分片
- 因此在 `cache=true` 模式里看到更多大分片，并不等于“压缩被 cache 弄坏了”

## 4. 为什么某些“有规律”的 payload 仍然保留 `raw`

### 4.1 关键样本

最值得关注的样本是：

- `offset=2129920, len=4096`
- 以及同一区域放大后的 `offset=2129920, len=32768`

这两段内容肉眼看上去都很有规律，例如：

- `f8ffffff0fffffff7fffffff...`
- `010400000204000003040000...`

### 4.2 用服务端同款 Go `zstd` 复算后的结果

用服务端同款 Go `zstd` 实现复算后，结果是：

- `4096B @ 2129920`
  - `zstd-1 = 4110`
  - `zstd-3 = 4110`
  - 原文只有 `4096`
  - 压完反而比原文大 `14` 字节
- `32768B @ 2129920`
  - `zstd-1 = 32782`
  - `zstd-3 = 32782`
  - 原文只有 `32768`
  - 同样比原文大 `14` 字节

因此，对这类样本，现网保留 `raw` 不是 bug，而是当前 `zstd-1/3` 的真实结果。

### 4.3 对照样本

对明显重复或零块样本，当前策略是正常的：

- `4096B @ 4096`
  - 纯零块
  - 会走 `solid-byte`
- `32768B @ 0`
  - 当前 `zstd-3 = 1020`
  - 压缩收益非常明显

也就是说，当前问题不是“压缩整体失效”，而是：

- 某一类强结构但非纯重复的数据
- 对当前选用的 `zstd-1/3`
- 压缩器建模不敏感

## 5. 压缩策略评估方向

### 5.1 当前更像是“算法级别问题”，不是“路径 bug”

同样的 `2129920` 样本，换高一点级别或换 `DEFLATE` 家族后，结果完全不同：

- `4096B @ 2129920`
  - `zstd-10 = 1995`
  - `flate(best) = 1945`
- `32768B @ 2129920`
  - `zstd-10 = 18768`
  - `flate(best) = 17992`

这说明：

- 当前 `zstd-1/3` 压不动，不代表这类数据不可压
- 更准确的结论是：
  - 这类样本对当前低级别 `zstd` 不敏感
  - 但对更强的 `zstd` 或 `DEFLATE` 家族是可压的

### 5.2 分段策略也值得单独评估

对同一段 `2129920 .. 2129920+32768` 的样本：

- 整段 `32KiB` 用 `zstd-10`：`18768`
- 拆成 `8 x 4KiB` 分别用 `zstd-10`：合计 `16506`
- 整段 `32KiB` 用 `flate(best)`：`17992`
- 拆成 `8 x 4KiB` 分别用 `flate(best)`：合计 `16398`

因此，在这类结构块上：

- 更细的 `4KiB` 分段反而比 `32KiB` 整段压得更好
- 这和当前某些读路径会放大成较大网络 `ReadAt` 的行为存在耦合

### 5.3 关于 `gzip`

当前可以考虑 `DEFLATE` 家族，但不建议把 `gzip` 容器本身作为第一候选：

- `gzip` 本质上是 `DEFLATE + gzip 头尾`
- 对当前自定义协议来说，文件格式封装价值不大
- 真正值得比较的是：
  - `zstd-3`
  - `zstd-10`
  - `deflate` 不同 level
- `gzip` 更适合作为“验证 `DEFLATE` 家族收益”的对照项，而不是协议首选编码

### 5.4 后续建议的 benchmark 方向

如果后续正式评估共享数据面压缩策略，建议至少覆盖以下维度：

- payload 类型：
  - 零块 / 纯重复块
  - FAT / bitmap / cluster table 这类 `4-byte` 结构表
  - 一般文件数据
- 分段粒度：
  - `4KiB`
  - `8KiB`
  - `32KiB`
  - `60KiB`
- 编码候选：
  - 当前 `solid-byte`
  - 当前 `zstd-1/3`
  - 候选 `zstd-10`
  - 候选 `deflate`

评价指标不应只看压缩率，还应同时看：

- 编码 CPU
- 解码 CPU
- 总线字节数
- 首次 miss 的额外延迟
- 同一逻辑读在不同网络请求粒度下的放大情况

## 6. 当前临时结论

当前可以先固定以下口径：

- 看到很多 `1514` 左右 TCP 分片，本身不说明异常
- 必须先回到 transport frame，再判断是否 `raw`
- 某些“看起来有结构”的 payload，当前 `zstd-1/3` 确实压不动
- 如果后续要压这类数据，更值得优先评估：
  - 更高 `zstd` 级别
  - `DEFLATE` 家族
  - 分段策略
