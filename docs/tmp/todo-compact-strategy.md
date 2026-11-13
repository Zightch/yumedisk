# compact 策略 TODO

本 TODO 是 compact 这一轮的执行文档，替代 2026-11-06 草案和 2026-11-07 的记分板版本。范围只在 `compact/` 和它的回放。线上 `server/internal/proto/compression.go` 和客户端 `network-core` 的编解码路径在上线条件满足前不动。

## 目标要求

compact 是和 cache 同类的纯组件：不做磁盘、不做套接字、不自己测 RTT、不做拥塞控制。

发送端按盘持有成本模型。一次调用的输入是原始字节、载荷起始偏移和这张盘的历史，输出是压缩码和 body。接收端只按码解码，不读发送端的历史。Rust 用 libzstd，Go 用 klauspost，两侧可以选出不同的码。同一侧、同一段历史、同样的编码结果必须得到同一个码。

线格式不变：`compress:u8` 字段和帧边界不变。`0` raw 和 `255` solid 全局固定，不随版本变化；`1..254` 是每个版本各自的码表，可以不同、部分重叠、改变含义或新增。版本 `0` 只有 `0/255`；版本 `1` 的 `1`=zstd-1、`2`=zstd-3；版本 `2` 是 cache 关闭时的套件，版本 `3` 是 cache 打开时的套件，两者都是独立的一套，不要求继承版本 `1` 的码表、决策或状态机，也不要求彼此相同。客户端挂载时的 cache 开关决定广告哪一套，服务端只声明两套都支持、不感知缓存档。

压缩版本和协议版本是两条轴。协议版本管帧头、握手字段和 body 形状；compact 版本管码表、编解码、分类、策略、阈值和基准表。`SessionOpen` 交换 `compact_versions`，双方取 `>0` 的最大交集；没有 `>0` 交集时回退版本 `0`；只有双方都声明了 `>0` 版本且没有共同 `>0` 版本时才在响应里带 warning；任一侧缺版本 `0` 才判会话无效。

代码归属同样按版本切开：版本 `1`、`2`、`3` 的编解码、分类、策略只在 `compact`；`server` 和 `network-core` 只保留版本 `0` 的原生 raw/solid 实现、协议映射和版本注册。版本 `0` 是唯一例外，不依赖 compact，compact 不可用时仍要能工作。

收益线不变：省下的字节不少于 `max(64, 原始长度的 5%)`，body 不超过 60 KiB；空载荷发 raw，全同字节发 solid-byte。

决策单元固定为实际发送单元：缓存路径的 32 KiB 对齐块，和不走缓存时按 60 KiB 切开的块。4 KiB 只作为分类用的子窗口，不作为发送单元，也不单独记账。

策略不选“一个全局默认码”，而是让每个桶在每个链路上接近该桶的最优码。链路由发送端测量，不由调用方传链路档。策略的输出要能写成一张 `B*` 表：每个桶、每个码在什么带宽以上值得发。

## 当前现状

线上规则在 `server/internal/proto/compression.go`：空载荷 raw，全同字节 solid-byte，短于 1 KiB raw，1–4 KiB 试 zstd-1，更长试 zstd-3，不过收益线就 raw。它没有分类器、成本模型和链路输入。

2026-11-08 确认：不做逐码能力位图，改用 compact 版本协商。`feat/compact-capabilities` 上的位图方案不合并，后续删除。

v1 编解码已收拢到 `compact` 的版本 `1` Context：`server/internal/proto/compression.go` 和 `network-core/src/protocol_client/io.rs` 只保留协议头映射和 v0 的 raw/solid。`zstd` 在 network-core 只作为测试依赖，server 的 `klauspost` 变为 compact 的间接依赖。

`compact` 已有：

- wire、codec、`select`、`classify`、两侧 `compact-bench` 和 v1 向量；
- `select` 无状态，按类别和长度分档；Balanced 对 sparse 选 zstd-high，Network 对 structured ≥32 KiB 也选 zstd-high；
- `RegionPolicy` 在 `compact/rust/src/policy/region.rs` 和 `compact/go/policy_region.go`：不可压窗口试一次 zstd-1，失败后按 1 MiB 区域指数退避，表窗口不退避；只在单测里使用，没有接回放，也没有接生产；
- `corpus-extract` / `corpus-measure` 两侧可用，19 列 TSV 含 4/32/60 KiB 的 zstd1/3/10 长度和两侧编码时间；
- `policy-replay` 能读 19 列 TSV，按 id 稳定哈希切训练/验证，算 raw、by-len、三列静态表和 oracle 的 `T` 与 wire，以及每桶 `B*`；
- 两侧已有 `BandwidthEstimator` 和 `AdaptivePolicy`（`compact/go/adaptive.go`、`compact/rust/src/policy/adaptive.rs`）；`policy-replay -online` 的 holdout 初步结果：phase 对 static / oracle 为 1.007 / 1.017，bstep 为 1.009 / 1.016；
- `network-core` 已按 path 依赖 `compact`，`io_driver` 在一次 `write_ready` 后把带宽写进 `TransportDiagnosticSnapshot.bandwidth_kbps`；策略还没消费这个值；
- `Analyze` 提供 `byte_entropy` / `delta_entropy` / `repeat_rate` / `table_score`，`Classify` 用它们把 PCM、字体和部分机器码从 `incompressible` 里分出来；
- `corpus-reclass` 可以按当前分类规则重写已有 TSV 的 `payload_class` 和 `feature`，不必重跑测量；
- 冻结静态表已生成：`payload|feature|size` 每侧 49 桶，三列带宽加兜底码；
- 语料：FAT32、exFAT、Win11 NTFS（`$MFT`/`$LogFile`/`$Bitmap`/目录索引 + 系统/用户文件），FAT 4 KiB 簇，窗口 4096/32768/61440。

已经量到：

- FAT 链：Go 的 level 1 和 level 3 过不了收益线，level 10 到 0.52–0.58；Rust 的 level 1 是 0.51–0.58。
- 文本：两侧 level 1 已经过线；实际语料上比率约 0.42–0.52，level 3 没有明显更低；JPEG/PNG/MP4 维持 raw。
- PCM 过去被 `classify` 判成 incompressible：Go 的快速档过不了大部分窗口，level 10 能过；Rust 的 level 1 能过。
  2026-11-08 后特征规则把大部分 PCM 改判 `structured`，Go 上 zstd-3 过线 46%、zstd-high 90%。
- 元数据（MFT、`$Bitmap`、目录、`$LogFile`）：两侧 level 1 已过线，比率 0.03–0.14。
- 4 KiB FAT 链上 Go 的 level 10 约 0.86 ms，60 KiB 约 8.6 ms；两者不成比例，测到的主要是每次调用的固定开销。
- 2026-11-08 重跑后 Go 的 0 计时从 FAT32 20 行、exFAT 9 行降到 1 行，Win11 NTFS 是 3/1829；
  Rust 三份都是 0。6 份 TSV、清单哈希和重跑命令见 `compact/corpus/README.md`。
- Go 的 `zstd1` 60 KiB 中位 9.1 µs、4 KiB 4.2 µs，长度差 15 倍而时间只差 2.2 倍，固定开销占主导；
  `zstd-high` 4 KiB 287 µs、60 KiB 5134 µs，基本成比例。Rust 的 `zstd1` 60 KiB 中位 76 µs，比 Go 慢约 9 倍。

新计时、四份 TSV 一起回放（`-holdout 0.5 -decode-ns 1`，同一清单两次 wire 一致）：

- `static-at-B` 对 oracle 的 `T`：Go 1.0076 / 1.0132 / 1.0054（1 Gbps / 100 Mbps / 20 Mbps），
  Rust 1.0162 / 1.0074 / 1.0061；wire 分别为 1.0217 / 1.0207 / 1.0046 和 1.0063 / 1.0062 / 1.0041；
- 单列 `static` 在 1 Gbps 上对 oracle 是 1.1204（Go）/ 1.0398（Rust），`by-len` 是 1.8779 / 1.3114；
- 在线层 `bstep`：Go online/static 1.0081、online/oracle 1.0137、切换 28 次；Rust 1.0082 / 1.0149、切换 31 次；
  `phase`：Go 1.0016 / 1.0093，Rust 1.0109 / 1.0272；
- 分阶段看 `bstep` 第一段（1 Gbps）：Go online/static 1.0031、Rust 1.0128；第二段（20 Mbps）：1.0082 / 1.0081。

这些数据已经足够确认静态表方向；语料在 2026-11-08 又扩了 Win11 NTFS，见下。

2026-11-08 扩语料后的六份 TSV 回放（验证集 Go 1819 / Rust 1822）：

- 特征档进桶前：`static-at-B` 对 oracle 的 `T` Go 1.0263 / 1.0144 / 1.0197，
  Rust 1.0372 / 1.0070 / 1.0059；Rust 1 Gbps 超 3%；
- 特征档进桶后（`content|payload|feature|size`，TSV 从 19 列变 20 列）：
  Go 1.0177 / 1.0187 / 1.0263，Rust 1.0244 / 1.0131 / 1.0133；wire 全部 ≤ 2.87%；
- 在线层在扩语料后回退：Go `bstep` online/oracle 1.0630、`phase` 1.0342，
  Rust 1.0251 / 1.0559；只回放 FAT32/exFAT 时仍 ≤ 3%（Go 1.0173 / 1.0093）。

### 距离 v2 定稿

| 门槛 | 状态 |
| --- | --- |
| 语料与计时 | FAT32/exFAT/Win11 NTFS 都已重跑；Go 0 计时 1/1/3 行，Rust 全 0 |
| 静态表 | 已冻结：生产桶键 `payload|feature|size`（每侧 49 桶），两侧三档 `T` ≤ 2.48%、wire ≤ 2.76% |
| 在线层 | 调参后 FAT/exFAT 上 ≤ 2.40%（Go）/ 1.85%（Rust）；Win11 上 Go 3.47% / 3.58%，Rust 1.34% / 2.57%；未接数据面 |
| 特征（第 4 项） | 已完成：PCM/字体从 `incompressible` 分出；JPEG 试压缩 2.8%（目标 < 1% 未达） |
| 变换（第 5 项） | 未开始 |
| compact 版本 Context | v0 端点原生，v1/v2 已接数据面；v3 未 |
| 版本协商（第 7 项） | 已完成：proto/server/client、v0 回退和协议版本 3 |
| 收拢 v1（第 8 项） | 已完成：v1 只在 compact；端点只留 v0 |
| 数据面接线 | v0/v1/v2 已接；v3 未接 |
| A/B（第 9 项） | cache 关（默认、主场景）：wire −48%～−93%；B_hat 接线后 4K 写方向已 raw，4K 随机仍 −6.5% IOPS / +2.2% p99，超 2%；cache 开 5 对 5：IOPS +13.9%、p99 −2.7%，顺序读写 +15%/+34% 时间；线上不切换 |
| v2/v3 双套件（第 10 项） | **cache 关 v2 已冻结**（向量、A/B、交付速率选列都完成）；v3 边界代码已存在，是下一个大头（与 v2 同等重要）；cache 开语料/独立表未做 |

生产侧缺三件事：

- `network-core` 已有 `bandwidth_kbps` 诊断，但策略还没消费，也没有把每条连接的估计共享给按盘策略；
- 协议没有 compact 版本协商；`3`/`4` 还不能发，旧端收到会在 `decodeDataPlanePayload` 的 `default` 分支返回 `ErrSessionBody`；
- `RegionPolicy` 的区域表只增不减，1 TiB 盘最坏约 100 万条。

## 当前重点（2026-11-10）

这一轮先把 **cache 关的 v2** 做完。cache 开与 v2 同等重要，是下一个大头：
v3 的调参、cache 开语料采样随后做；会话重协商（第 12 项）仍待定。默认关只
说明初次使用的路径，不改变 cache 开的主场景地位。

v2 定稿前必须补回一个测量前提：客户端写压缩默认是关的
（`NetworkRuntimeConfig::default().compression_enabled = false`），tauri 的
draft/import 也硬编码 false，挂载时不会把磁盘的压缩开关写回已打开的会话。
所以 A/B 的“压缩开”臂必须显式 `nc compress=true`，并同时打开服务端
`[network] compression_enabled`；“压缩关”臂两侧都关。每轮记录 `nc` 状态，
不能再混用。

cache 关 v2 的验收：

- 两个方向都真的在压缩（顺序写、4K 写、顺序读的 payload/raw 都要明显小于 1）；
- 回环 4K 随机 IOPS/p99 的退化尽量进 2%，或明确记录接受的偏差；
- 1 ms RTT 和 50/200 Mbps 非对称链路上不出现“压缩反而更慢/更费”的回归；
- 客户端 + 服务端 CPU 不超过单核 10%；
- 4 KiB raw 逃生口不能被客户端 busy-time 估计误触发（慢链路上写不能整段 raw）。

进展（2026-11-10）：

- 客户端 compact context 池已完成（最多 8 个空闲，锁只保护取出/放回）；
- 两端容量信号已实现：服务端和客户端都读 `cwnd/RTT`，选列优先容量、busy-time 兜底；
- 回环上 4K 已按表选 raw：IOPS 中位数从兜底列的约 800 回到约 994，
  p99 从 4.45 ms 到 3.14 ms；32/60 KiB 和小文件继续压缩；
- 2026-11-10 定稿：改用“已交付字节速率的 20 s 滑动窗口最大值”（Linux
  `tcpi_bytes_acked`，Windows `BytesOut`，100 ms 采样），选列只用这个单一信号，
  busy-time 仅作诊断；vm_debian tc 整形（50/200 Mbps）与回环都已验证。
- 2026-11-10 定稿 A/B（同会话 5 对 5）：4K IOPS −2.5%（1076–1159 对
  1045–1165）、p50 +0.1%、p99 +1.3%；顺序写 +22%、顺序读 +10%、
  小文件 +8–12%；wire 顺序写 0.39、顺序读 0.52、小文件 0.13，4K 走 raw。
  4 KiB raw 门限降到 0.3162（与 1 Gbps 列对齐），0/255 解码走原生快路径。
- 2026-11-10 冻结：`vectors/v2`（wire + policy）已补齐，bench/Go/Rust/server
  测试全过；v2 的码表、0.3162 的 4K 逃生口和“变换先于 raw 兜底”不再修改。
  cache 关 v2 完成；下一个大头是 cache 开/v3。
- 2026-11-11 cache 开 v3 基线（回环 5 对 5）：同表 v3 对压缩关 4K IOPS −26%、
  p99 +11%，4K 读/写 wire 0.70/0.58。原因是 32 KiB 缓存块没有 4 KiB raw 逃生口，
  两个方向每块都压缩，回环上 CPU 成本全暴露。回环不作为验收。
- 2026-11-12 tc 整形 50/200 Mbps 的 cache 开 A/B（各 3 轮）反过来了：
  4K IOPS +21.4%、p99 −40%、顺序写 −28% 时间、小文件创建 −45%；只有顺序读
  +3.5%。v3 保持同表（候选 A），不做候选 B；≥1 Gbps 的 cache 开优化留给 v4。

## 工作内容

按顺序执行，首项是当前优先动作。

1. 修测量底座，先让 `T` 可信。
   - 固定单元：32 KiB 对齐块和 60 KiB 任意偏移块分开统计，记录 `(offset, length, sha256)`，清单哈希冻住。
   - 语料从实际 Win11 镜像抽：`C:\Windows\System32`、`Program Files`、用户文件（JPEG/MP4/MP3/DOCX/ZIP）、NTFS `$MFT/$LogFile/$Bitmap`，保留现有 FAT/exFAT。
   - 重跑 `corpus-measure`：两侧已改成先加大批量到一轮至少 2 ms，再取三轮里每轮最低的单次耗时；出现 0 时 stderr 告警。旧 TSV 不能复用；重跑前后用同一份清单哈希。
   - 预计算每窗口 × 每码 × 两侧的 `(encoded_len, encode_ns, decode_ns)`，写成 TSV；之后所有策略查表回放。
   - 个人文件字节、VHD、切片 bin 不进 git；仓库只提交清单哈希和 TSV。虚拟机磁盘保持挂载，不要删除 `C:\corpus`。
   - 退出条件：同一清单两次回放 wire 一致；Go 的时间不再大量为 0；4 KiB 和 60 KiB 的耗时与长度大致成比例。
   - 2026-11-08 状态：语料、重跑和 wire 一致性已完成；Go 的 0 计时降到 1/877、1/858、3/1829。
     比例条件只对 level 10 成立；Go 的 level 1 在 4 KiB 到 60 KiB 上只差 2.2 倍，是固定开销
     和内存拷贝主导，已按实际值进成本表。`decode_ns` 还没有实测，回放仍用 `-decode-ns 1`。

2. 做静态成本表。
   - 桶：类别 × 长度档（4–8 KiB、8–32 KiB、32–60 KiB）× 特征档（表窗口、非表窗口）；两侧各一份，每侧不超过 64 个。
   - 每个窗口每个码算 `saving_ratio` 和 `cpu_per_byte`，按桶聚合。
   - 输出三列 per-B 表：每个 B 上选该桶的最优码。运行时用 `B_hat` 选列；`B` 未知时用最小最大后悔值兜底。三列都在按 id 稳定切分的验证集上评估，不按四条链路硬编码。
   - 输出两侧的 `B*` 表，`by-len` 作为对照。
   - 退出条件：`static-at-B` 对 oracle 的 `T` 后悔在三条带宽上不超过 3%，wire 不超过 8%；最小最大兜底列在 1 Gbps 上可以更差，但要记录差距。
   - 2026-11-08：特征档已进桶（`content|payload|feature|size`），两侧三档 `T` ≤ 2.63%、
     wire ≤ 2.87%，退出条件满足。
   - 2026-11-09：去掉生产拿不到的 `content`，特征档扩到 9 类，桶键固定为
     `payload|feature|size`（每侧 49 桶）；两侧三档 `T` ≤ 2.48%、wire ≤ 2.76%。
     冻结常量由 `cmd/table-freeze` 生成到 `go/static_table.go` 和
     `rust/src/policy/static_table.rs`，运行时入口是 `StaticCode` / `static_code`。

3. 加在线层，学 `B` 和每桶的 `(saving_ratio, cpu_per_byte)`。
   - 两侧已写：`compact/go/adaptive.go` 和 `compact/rust/src/policy/adaptive.rs`；`BandwidthEstimator` 管 `B`，`AdaptivePolicy` 管每桶 EWMA、LCB 门控、UCB 探索和迟滞；`policy-replay -online` 跑 `bstep` 和 `phase` 两个场景。
   - 用 `B_hat` 和每桶 EWMA 的 `saving_ratio` / `cpu_per_byte` 选码；离线表只提供先验，不单独存一份运行时列。
   - `B` 在 physical writer 的 `write_ready` 批上测 busy 时间，EWMA 更新；只算写 socket/TLS 的时间，不含排队。
   - 每桶每码维护折扣 EWMA 和计数；用 `B*` 和 `B_hat` 决定发不发，用 LCB 门控、UCB 探索、令牌限量、迟滞防抖。
   - 状态固定大小；按盘持有，用宿主级先验初始化；盘数用 LRU 限制。
   - 退出条件：在线表对 oracle 的 `T` 后悔不超过 3%；1 Gbps 上比最小最大兜底列更接近 oracle；20 Mbps 上比最小最大列差不超过 1%；每桶切换不超过 3 次。
   - 2026-11-08 回放：`T` 后悔满足（Go 1.37%、Rust 1.49%），20 Mbps 差距满足（0.82% / 0.81%）；
     1 Gbps 上在线层比单列 `static` 差 0.31%（Go）/ 1.28%（Rust），这条未满足，暂记为止损点。
   - 扩到 Win11 语料后冷启动回退：Go `bstep` online/oracle 6.30%、`phase` 3.42%，
     Rust 2.51% / 5.59%；FAT32/exFAT 上仍 ≤ 3%。需要单独的冷启动/回退策略。
   - 2026-11-09：根因是 LCB 的 CPU 半径（10 ns/byte）在 1 Gbps 下把有种子收益的桶
     压成负值。调成 saving 半径 0.25、CPU 半径 0.5、探索 256 后，FAT32/exFAT 上
     Go 1.0148 / 1.0240、Rust 1.0101 / 1.0185，都 ≤ 3%；Win11 上 Go 1.0347 / 1.0358
     仍略超，剩余是桶内异质性（桶内最优单一码对 oracle 也差 5.5%）。

4. 补特征，拆开 `incompressible`。（2026-11-08 已完成）
   - 在 `classify` 之外加 `table_score`、`delta_entropy`、`repeat_rate`，只从 1 KiB 采样算。
   - 用这三个特征把 JPEG/PNG/MP4 和 PCM/字体/机器码分开；分不开的窗口才走探索令牌。
   - 已实现：`go/features.go`、`rust/src/policy/features.rs`；门槛是差熵 < 13 bit、
     字节熵 < 7 bit、重复率 ≥ 3% 或表项得分 ≥ 30% 任一成立就判 `structured`。
   - 退出条件：PCM 在 Go 上不再被直接跳过（满足，`pcm|structured` zstd-3 过线 46%）；
     字体在 Go 上不再只能靠 level 10（满足，`ttf|structured` zstd-1/3 过线 89% / 96%）；
     JPEG 的试压缩次数降到 1% 以下（未满足：新改判窗口占 2.8%、其中 92% 过线；
     加上原有 `structured` 窗口，JPEG 总试压缩比例 13.3%）。

5. 试一次变换，替代 level 10 和 flate。
   - 对 `looks_like_table` 的窗口做 delta-u32，再接 zstd-1；PCM 试 16-bit delta 或 byte-shuffle。
   - 新码先只在 bench 和向量里出现，不进生产。
   - 退出条件：同一批窗口上，变换的 `T` 比 level 10 低 30% 以上，wire 不明显变差；达不到就删掉这条路线。
   - `4` chunked-flate 不再作为默认候选，只在变换失败且确有窗口需要时保留解码。
   - 2026-11-09 结果（Go，三份语料）：`delta-u32` 在表窗口上对 level 10 的 `T` 比值
     0.150 / 0.345 / 0.650，wire 0.922，三档都过 30% 目标，保留；`shuffle16` 在 PCM 上
     0.138 / 0.421 / 0.755，20 Mbps 差 5 个点未达标，作为高带宽候选留在 bench；
     `delta-u16` wire 差 21%，淘汰。变换代码只在 `go/transform.go`、测量工具和测试里。

6. 做回放验收，按实际请求顺序。
   - trace 用实际的 `(offset, length)` 顺序，不用切片顺序代替。
   - 测累计后悔、前 1k 窗口的冷启动后悔、内容切换后的适应窗口数、链路阶跃后的适应窗口数、每桶码切换次数、最坏单窗口时间比。
   - 内容切换至少四段：元数据 → JPEG → 文本 → PCM；链路阶跃至少一次 1 Gbps → 20 Mbps。
   - 退出条件：回放里的胜者在非平稳和阶跃场景下仍然成立，且没有抖动。
   - 2026-11-09：`TestWorkloadTrace` 在真实 whole 运行时上采集 800 条
     `(phase, op, offset, length)`；`policy-replay -trace` 按顺序回放并报告
     累计后悔、前 1k 后悔、阶段适应窗口、切换次数和最坏单窗口。
     Go online/oracle 1.0352、最坏 1.93×；Rust 1.0055、最坏 1.50×；无抖动。
     新增 `Stale(4)` 最小最大后悔兜底，消掉了 24.5× 的链路阶跃异常窗口。
     未收敛：Go `meta` 阶段 1.197（`adapt=-1`）。原因是 4 KiB 元数据窗口的
     编码成本方差大，桶均值选压缩、单窗口 oracle 选 raw；带宽下限 1 KiB 实验
     已回退。等版本 2 接上 `delta-u32` 变换再做这一阶段。

7. 加 compact 版本协商，放在新码之前。
   - 版本表固定为 `0/1/2`：`0` = `0/255`；`1` = `0/1/2/255` 加按长度试 zstd；`2` = 这一轮 compact 定稿的系统。`0` 必须在两侧集合里。
   - `SessionOpen` 请求：authID + `compact_versions`（`version_count u8` + `u16[]`，升序去重，最多 64 个）。响应：`selected_compact_version` + 服务端 `compact_versions` + `warning u8`。
   - 双方取 `>0` 的最大交集；没有 `>0` 交集选 `0`；只有双方都声明了 `>0` 版本且没有共同 `>0` 版本时才带 warning；任一侧缺 `0` 用 `StatusCompressionVersionMismatch` 拒绝。
   - gateway 只透传；storer 选择；gateway-storer 内部 `SessionOpen` body 带客户端集合。
   - 旧 8 字节 `SessionOpen` 拒绝；协议版本升一次，compact 版本之后独立演进。
   - 退出条件：`{0,1,2,3} ∩ {0,2,3,4}` 选 `3`；双方都有 `>0` 但无共同 `>0` 时选 `0` 且带 warning；任一侧只有 `{0}` 时选 `0` 不警告；缺 `0` 拒绝；端点 v0 原生拒绝 `1/2/3/4`。

8. 收拢 v1 编解码到 compact，端点只留 v0。（已完成）
   - `compact` 的版本 `1` Context 成为 v1 的唯一实现：按长度选 zstd-1/zstd-3、收益线、solid/raw 兜底都搬进去。
   - `server/internal/proto/compression.go` 和 `network-core/src/protocol_client/io.rs` 删除重复的 zstd、savings floor 和全同字节判断，只保留协议头映射和 v0 的 raw/solid。
   - 端点版本注册 = `0`（原生）+ `compact.SupportedVersions()`；v0 不依赖 compact。
   - v0 的原生实现留在 server/network-core；`compact` 不提供 v0 Context。
   - 退出条件：v1 的 wire 字节与旧实现一致；v0 在 compact 不可用时仍能解 `0/255`；代码里搜索不到第二份 v1 选码规则。

9. 端到端 A/B，最后替换线上。（2026-11-09 首轮未通过 IOPS/p99 门槛）
   - 三种负载：顺序大文件复制、4K 随机 DiskSpd、元数据密集的小文件树；缓存开和关各一次。
   - 看 wire 字节、IOPS、p50/p99、两端 CPU。
   - 接受条件：压缩类负载 wire 降 20% 以上；lan 上 IOPS 和 p99 退化不超过 2%；CPU 不超过单核的 10%。
   - 满足后按 `compact/docs/integration.md` 先接解码、再接编码、最后删除按长度试 zstd 的路径。
   - 2026-11-09 结果：vm_win11 + rust-cli（cache 关）+ 256 MB 内存盘；wire 顺序/随机
     −48%～−52%，元数据 −88%～−93%；但 4K 随机 IOPS −9.7%、p99 +11.9%，顺序吞吐
     +39%～57% 时间，未过 2% 门槛，线上规则不切换。还修了 server classifier 用 v1
     解码 v2 写 payload 的 bug（`ValidateReadWriteHeader`）。cache 开和真实 LAN 未测。
   - 4K 路径优化：客户端按会话复用 `CompactContext`（原来每请求新建），4K 随机
     从 −9.7% IOPS / +11.9% p99 收到 −2.6% / +3.2%；顺序读仍 +18%，是压缩 CPU
     成本。1 ms RTT 模拟各 3 轮：4K 随机 −3.1% IOPS / +4.4% p99，顺序吞吐反而
     −5%～−7% 时间；与本机回环结论一致。线上规则不切换；要压到 2% 内需要把
     `B_hat` 接进 v2 或对 4K 直接选 raw/快码。
   - 缓存档：客户端默认 cache 关，但客户很可能打开，cache 开按一等场景处理。
     已测 cache 开 + 压缩开 3 轮（4K 随机 IOPS 1408–1562、p50 0–450 µs、
     p99 2.9–3.5 ms；4K wire 比仍约 0.52），缺同场景压缩关对照。
     第 1 步补 cache 开 5 对 5，判定命中是否把压缩代价稀释，再决定 v3 是否保留
     4K raw 逃生口。

10. 定稿 v2（cache 关）并加入版本表。（2026-11-09 已组装，向量和 A/B 未完成）
   - A/B 通过后，把这一轮定稿的码表、策略/状态机和默认值写成不可变版本 `2`；v2 是独立系统，不要求继承 v1。
   - v2 仍受数据面契约约束：单帧 body ≤ 60 KiB、解压长度由协议头给出、收益线、raw 兜底。
   - `0`/`255` 仍全局固定；v2 只自定义 `1..254`。
   - 两侧 `SUPPORTED_VERSIONS` 加入 `2`；v2 的码是否符合旧码表不影响选择。
   - 补 v2 向量（带版本号）和回放；v1 向量保留。
   - 退出条件：v2 的向量、回放和 A/B 都有记录；版本 `0/1` 保留，旧会话仍可使用。
   - 2026-11-09：码表固定为 `0/255` + `1/2/3/5/6`，两侧 Context、server 和
     network-core 都已支持版本 2，`supported_versions` 为 `{1,2}`。数据面目前用
     冻结表的兜底列（没有 `B_hat`）；`vectors/v2` 和 A/B 还没做。

11. 定义 v3（cache 开）并冻结独立套件。
   - 版本边界先落地：`VERSION_V3`、`supported_versions` 加 `3`、两侧 Context
     支持 `3`；v3 有独立的策略入口，初始复用冻结表、不带 v2 的 4K 高带宽 raw
     逃生口（那是 cache 关的延迟保护）。
   - 2026-11-09：边界已落地（compact Go/Rust、server 版本门和 context 池、
     客户端广告集与重连复用）；顺手修了客户端写路径一直没用上 `B_hat` 的
     接线错误。cache 开 5 对 5 基线显示 4K 随机没有压缩代价（IOPS +14%、
     p99 −3%），顺序读写 +15%/+34% 时间。剩余：cache 开采样、v3 表冻结、
     两个 v3 候选的回放与 A/B。
   - 服务端只是能力集加 `3`，不感知缓存档；客户端按挂载 cache 开关决定广告集
     （off `{0,1,2}`、on `{0,1,2,3}`），重连复用同一份广告集。
   - 补 cache 开语料：客户端加环境变量门控的窗口采样口（类似
     `YUMEDISK_WIRE_STATS`），在 cache 开挂载下记录 `payload|feature|size` 与
     实际可省字节，用 `table-freeze` 生成 v3 表替换 v3 的临时表。
   - 退出条件：cache 开 5 对 5 的压缩关/开基线、v3 表回放验收和 cache 开 A/B
     都有记录；v2 行为不变。

12. （待定，暂不实现）未挂载时改 cache 的会话重协商。
   - 场景：tauri 客户端在未挂载状态也持有会话连接；用户改 cache 开关后，需要把
     套件从 v2 切到 v3（或反向），但 close+open 会把会话判成失效，触发重连和
     UI 状态抖动。
   - 方向：优先做原地 `SessionRenegotiate`——同一个 session id，body 带新的
     `compact_versions`，服务端原子地换版本并回 `selected`；不换 session id、
     不重新 describe、不动网关路由。完整的新 session id restart 留给以后
     “挂载中切换/换服务端绑定”的场景，协议体预留新 id 字段。
   - 约束：挂载中仍然不允许修改 cache（维持现状）；只有未挂载、无数据面在途帧
     时才能触发。v2/v3 目前共用冻结表，实际行为差异很小，等 v3 有自己的表
     之后再落地。

## 实现细节

### 接口

```text
send(offset, bytes) -> (code, body)
recv(code, body, length) -> bytes
observe(bucket, code, raw_len, body_len, encode_ns)
bandwidth(bytes, busy_ns)
```

`send` 只编码一次，返回的 body 直接发送；不过收益线时返回 `(raw, bytes)`，调用方丢掉编码结果。`recv` 只解码。`observe` 和 `bandwidth` 由发送端在发送后调用，不进入接收端。

### 计时

- 单次计时在本机时钟上会落成 0 或几百微秒的跳变；`corpus-measure` 先 warmup，再加大批量到一轮至少 2 ms，取三轮里每轮最低的单次耗时；连续读到 0 时最多重试 5 轮。
- 出现 0 时写 stderr，不把 0 当免费；带 0 的行不能进 `T`。
- 同一窗口的 wire 字节必须两次一致；计时只用于成本表，不参与 wire 判定。

### 带宽

```text
B ← clamp((1-β)·B + β·(bytes·8 / busy_ns), 1 Mbps, 100 Gbps)
β = 0.1；busy_ns < 1µs 或 bytes < 8 KiB 的样本丢弃
首帧直接采用；之后 EWMA；连续两帧出现 4 倍以上变化时直接取新样本
启动时样本不足用 100 Mbps
```

`busy_ns` 统计一次 socket 写入批的时间。plaintext 计 socket 写入字节，TLS 计密文字节；当前实现是 `write_ready` 批级，不是单 frame，批里通常只有一个在途 frame。

### 桶与成本

```text
saving_ratio    = (raw_len - body_len) / raw_len
cpu_per_byte    = encode_ns / raw_len
decode_per_byte = 静态表[code, 长度档]

B*(bucket, code) = 8·saving_ratio / (cpu_per_byte + decode_per_byte)
benefit          = 8·saving_ratio / B_hat - cpu_per_byte - decode_per_byte
```

`B*` 用 Gbps。`cpu_per_byte` 和 `decode_per_byte` 用 ns/byte，`benefit` 是 ns/byte。决策时对每个码算 `benefit`，选最大的；没有正的就不发。

### 在线更新

```text
n  ← γ·n + 1
sr ← (1-α)·sr + α·saving_ratio
cp ← (1-α)·cp + α·cpu_per_byte
```

`α = 0.05`，`γ = 0.95`；floor 失败用 `α = 0.25` 快速回落。

### 选择与探索

```text
r   = k / sqrt(1 + n)
UCB = 8·(sr + r)/B_hat - (cp - r_c) - dp
LCB = 8·(sr - r)/B_hat - (cp + r_c) - dp
```

`k` 和 `k_c` 取该桶观测幅度的上限，随 `n` 增大收缩；`dp` 是这个码的 `decode_per_byte`。

- 当前码是 raw 时，只有某个码的 `LCB > margin` 才切过去；`margin` 取 raw 线路时间的 1%。
- 当前码是压缩码时，若另一个码的 `LCB` 比它高出一个 `margin`，切到那个码；若当前码的 `LCB < -margin`，切回 raw。
- 每 256 个窗口发一张探索令牌；有令牌时按 `UCB` 选，不受当前码限制。
- 当前实现的半径常量为 saving 0.25、cpu 0.5 ns/byte，都除以 `sqrt(1+n)`；
  2026-11-09 验证这两个值能让 1 Gbps 下的种子收益不被 LCB 误杀。
- 平局按码序；不使用随机数。

### 桶与状态

- 类别沿用 `PayloadClass`，再加 `table_score` / `delta_entropy` / `repeat_rate` 三个档。
- 每桶每码 2 个 EWMA 和 1 个计数；每桶再加 2 个幅度和 1 个当前码。每侧 64 桶 × 4 码约 4 KB。
- 按盘持有；宿主级先验用伪计数 `n₀ = 8` 初始化。
- 盘数超过 64 时按 LRU 淘汰；不落盘，重启从先验开始。

### 回放

- 读预计算 TSV：`window_id, offset, length, class, feature, code, encoded_len, encode_ns, decode_ns`。
- 静态表先从 TSV 读入回放；接生产时生成两侧常量，避免运行时读文件。
- 每个策略实现 `send` / `recv` / `observe` / `bandwidth`，由回放驱动。
- 报告 `T`、wire 字节、编码次数、回退次数、累计后悔、切换次数。
- `T` 用现有定义；depth 1 的 RTT 项对所有码相同，报告里同时给出去掉 RTT 的 `T`。

### compact 版本协商

版本表：

| 版本 | 压缩码 | 策略 | 实现位置 |
| --- | --- | --- | --- |
| `0` | `0` / `255` | 空载荷 raw，全同字节 solid，其余 raw | server/network-core 原生 |
| `1` | `0/1/2/255` | 当前按长度试 zstd 的线上基线 | `compact` 的 `Context(1)` |
| `2` | 由 compact 定稿 | cache 关的套件；自定义码表、策略或状态机；不要求继承 `1` | `compact` 的 `Context(2)` |
| `3` | 由 compact 定稿 | cache 开的套件；独立码表、策略或状态机；不要求与 `2` 相同 | `compact` 的 `Context(3)` |

缓存档与版本选择：

- 能力集：两侧 compact 都实现 `{1,2,3}`，服务端注册 `{0,1,2,3}`；服务端不感知客户端的缓存档。
- 广告集：客户端按挂载时的 cache 开关决定——cache 关 `{0,1,2}`，cache 开 `{0,1,2,3}`。
- 选中结果：新服务端上 cache 关选 `2`、cache 开选 `3`；服务端只有 `{0,1,2}` 时 cache 开降到 `2`；
  只有 `{0,1}` 时都降到 `1`；只有 `{0}` 时回退 `0`。
- 重连必须复用首次打开的广告集，不能因为连接变化重新决策缓存档。
- 已知偏差：只读挂载在 describe 之后才会被媒体层强制关 cache，而版本在 open 时已选定，
  所以 `cache=on` 的只读挂载可能协商到 `3` 但实际无缓存。目前 v3/v2 只差策略，不影响正确性。

### 代码归属

- v1/v2/v3 的编解码、分类、策略只在 `compact`。
- v0 只在 server/network-core 原生；`compact` 不提供 v0 Context。
- 端点版本注册 = `0` + `compact.SupportedVersions()`；v0 不依赖 compact。
- 数据面按 `selected_compact_version` 选择原生 v0 或 compact Context；v1/v2/v3 都走 compact。
- 选码策略按角色各自拥有：客户端写方向和服务器读方向各有入口，服务端不引入客户端的缓存档逻辑。

### 码表属于版本

- `compress:u8` 中 `0` raw、`255` solid 全局固定，协议层可以直接识别。
- `1..254` 是每个版本各自的码表：v0 没有 `1..254`；v1 是 `1`=zstd-1、`2`=zstd-3；v2 可以完全不同，不要求与 v1 匹配、对应或部分相同。
- 同一个数字在不同版本里含义不同是允许的；日志、向量、回放记录 `(compact_version, code)`，不能只记 code。
- 通用 raw/solid 判断可以直接看 `0/255`；其余码必须走版本 `Context`，不能拿 v1 的码表解释 v2。
- 发送端决策/学习可以任意有状态；接收端默认逐帧无状态。如果 v2 的解码依赖跨帧状态，必须同时定义顺序、重置和恢复；当前并发 `ReadAt`/`WriteAt` 不提供这种保证。

`SessionOpen` 请求：

```text
authID: u64
version_count: u8
compact_versions: u16[version_count]   // 升序、去重、最多 64 个，必须包含 0
```

成功响应：

```text
selected_compact_version: u16
server_version_count: u8
server_compact_versions: u16[server_version_count]
warning: u8        // 0 none, 1 no_common_compression_version
```

- `selected_compact_version = max((client ∩ server) - {0})`，交集为空时取 `0`；
- `warning = 没有共同 >0 版本 && max(client) > 0 && max(server) > 0`；
- 对端只有 `{0}` 表示它没开压缩，属于预期配置，不警告；
- 任一侧缺 `0` 返回 `StatusCompressionVersionMismatch`，会话失败；
- gateway 只透传 `compact_versions`、选中版本和 warning，不解释版本内容；
- session record / `DiskSession` 存 `selected_compact_version`，数据面只拿 `Context(selected)`；
- v0 context 只接受 `0`/`255`，其他码判非法；v1 只接受 `0/1/2/255`；v2 的码表由 v2 定义。
- 协议版本升一次；compact 版本 `0/1/2` 之后独立演进，不再牵动协议版本。

## 问题约束

- 不做全 RL、在线神经网络、每区域 bandit、zstd 级别 AIMD、compact 内置拥塞控制、在线字典。这些方案在状态大小、样本成本或可测性上至少有一项不满足。
- 探索只花 CPU：收益线不过就回退 raw，wire 不会比 raw 差；探索令牌按窗口比例限量。
- 解码耗时对发送端不可见，用静态表估值；这是本方案已知的误差来源。
- `B_hat` 必须来自 physical writer 的 busy 时间；拿不到就先用连接已发送字节和耗时的统计，不允许拍一个固定链路。
- 两侧当前都把 `BandwidthEstimator` 放在 `AdaptivePolicy` 里；接生产时改成每条连接一个估计器，按盘策略只读 `B_hat`。
- 4 KiB 不是发送单元；不要按 4 KiB 记账来选码。
- `Profile` 只保留给 `select` 对照；`send` 不读档位，读 `B_hat`。
- `RegionPolicy` 的 1 MiB 区域表不作为目标；新策略接入后删除，或只保留一个 extent 位。
- v0 不依赖 compact；compact 不可用时 v0 仍能工作。
- v1/v2 的编解码不得在 server/network-core 重复实现；端点只保留协议映射和 v0。
- v2/v3 是独立系统，不从 v1 继承，也不要求彼此相同；v0/v1/v2/v3 各自维护 `1..254` 码表，`0`/`255` 全局固定。
- 缓存档是客户端挂载策略：客户端决定广告集，服务端只声明能力集，不在服务端代码里出现“cache 开/关”。
- 不得用 v1 的码表解释 v2 的 `1..254`；日志和向量带 `selected_compact_version`。
- 发送端决策/学习可以有状态；接收端默认逐帧无状态。跨帧状态码必须定义顺序、重置和恢复。
- 版本 `0` 必须在两侧集合里；缺 `0` 判会话无效，不静默降级。
- 线上 `v1` 行为不变；版本协商、`v0`/`v1` context 和 `v2` 接线先在 `feat/compression-version-negotiation` 分支上做。
- `select` 仍然是无状态对照；它和 `send` 的行为差异写进 `policy.md`。

## 开发原则

本轮遵循 [`docs/development/development-principles.md`](../development/development-principles.md)。不在这里另写、改写或摘录一套原则。重点：

- 最小核心：先修测量，再做表；在线层最后加。
- 删除优先：`4` 不作为默认候选；`RegionPolicy` 的区域表在新策略接入后删除。
- 单一来源：链路由 `B_hat` 一个来源，内容由每桶统计一个来源。
- 单一来源：v1/v2 的编解码只在 compact；v0 原生在 server/network-core，是唯一例外。
- 版本冻结：`0`/`1` 现在冻结；`2`（cache 关）和 `3`（cache 开）分别在各自的回放和 A/B 通过后加入版本表，加入后不可修改。
- 文档跟随实现：`policy.md` 和 `compact/README.md` 在行为变化时同步。

## 测试和联调说明

单元测试：

- `B*` 和 `benefit` 在给定输入下可复算；公式测试注入编码长度和耗时，不调用编解码器；
- EWMA 在固定序列上收敛到期望值；
- LCB/UCB 的选择结果在置信区间内，令牌节奏固定；
- 迟滞不抖动，平局结果稳定；
- 状态大小固定，盘数超限按 LRU 淘汰；
- 版本选择：`{0,1,2,3} ∩ {0,2,3,4}` 选 `3`；`{0,1} ∩ {0,2}` 选 `0` 且带 warning；`{0,1,2,3} ∩ {0}`、`{0} ∩ {0,2,3,4}`、`{0} ∩ {0}` 选 `0` 无 warning；缺 `0` 拒绝；乱序、重复、空、超过 64 个判 BadBody；
- 缓存档选择：cache 关广告 `{0,1,2}`、cache 开广告 `{0,1,2,3}`；服务端 `{0,1,2,3}` 上分别选 `2`/`3`；服务端只有 `{0,1,2}` 时 cache 开降到 `2`；只有 `{0,1}` 时都降到 `1`；重连后选中版本不变；
- `0`/`255` 在所有版本一致；v1、v2、v3 的 `1..254` 可以映射到不同码表（v2/v3 定稿后补）；
- 端点 v0 原生只接受 `0/255`；compact v1 接受 `0/1/2/255`；v2/v3 定稿后补；
- v1 收拢后 wire 字节与旧实现一致；compact 不可用时 v0 仍可 roundtrip；
- 空载荷、solid-byte、短于 1 KiB 不改变统计；
- floor 失败快速回落，成功恢复。

回放工具：

- `-holdout` 对同一清单两次切分一致；
- by-len 在 <1 KiB、1–4 KiB、≥4 KiB 上分别选 raw、zstd-1、zstd-3；
- 0 时长、0 长度和不合格 body 不进入 `T`。

在线策略：

- 带宽估计的首帧、4 倍阶跃、单次异常和 2 倍变化分别给出预期；
- 内容切换后 100 个窗口内从 zstd-1 回到 raw；
- 令牌节奏固定，平局稳定；
- `-online` 同一 TSV 两次结果一致。

回放测试：

- 同一清单、同一策略、同一编码器，wire 字节两次一致；
- raw、`by-len`、静态表、在线表四列都能在两种单元和三条链路上产出 `T`；
- 在线表对 oracle 的 `T` 后悔不超过 3%，且优于最小最大兜底列；
- 链路阶跃后，`B_hat` 在 100 个窗口内进入新带宽的 ±20%；
- 每桶切换不超过 3 次；
- 缺少语料时跳过并写明没跑，不拿合成数据冒充。

命令：

```text
cd compact/rust && cargo test
cd compact/go && go test ./...
cd compact/go && go run ./cmd/policy-replay -tsv <TSV> -holdout 0.5 -out report.tsv
cd compact/go && go run ./cmd/policy-replay -tsv <TSV> -holdout 0.5 -online -scenario bstep -b1 1 -b2 0.02 -out online.tsv
```

联调：

- 版本协商先跑一次 `{0,1,2,3}` / `{0,2,3,4}` 和一次无 `>0` 交集；
- gateway 分布式和 `whole` 各跑一次；
- vm_win11 上按三种负载做 A/B，记录 wire、IOPS、p50/p99、CPU；
- 接受条件不满足就保留线上规则，不扩大范围。
