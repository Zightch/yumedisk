# 慢链路下 cache 开导致挂载/识别变慢 TODO

状态：抓包工具与首轮矩阵已完成，当时的结论指向客户端→服务端写放大（2026-11-25）。
那轮数据来自 32 KiB 块 + `pre_write`/`temp` RMW 的旧实现；当前实现已改为 4 KiB 块 +
单一 `flush` 层（见「当前实现前提」）。本文保留首轮数据作对照，剩余工作是在当前实现上
重跑矩阵，确认问题是否仍然存在。
8 配置 × 5 链路的正式矩阵见
[cache-compression-recognition-matrix-2026-11-30.md](../validation/cache-compression-recognition-matrix-2026-11-30.md)。

## 0. 方向约定

本文描述的是客户端 `vm_win11` 访问服务端 `vm_debian` 上网络盘的场景。为避免
“上行/下行”在不同视角下互相矛盾，本文统一使用明确的物理方向：

- **客户端→服务端**：客户端发出的请求、写数据、控制帧。
- **服务端→客户端**：服务端返回的响应、读数据、通知。

客户端和服务端子项目可以各自保留“上行/下行”，但必须在子项目自己的术语说明里
先定义：

- 服务端子项目：上行 = 服务端→客户端，下行 = 客户端→服务端。
- 客户端子项目：上行 = 客户端→服务端，下行 = 服务端→客户端。

除这两个子项目外，公共文档不允许出现没有方向说明的裸“上行/下行”；需要写方向
时直接用“客户端→服务端”或“服务端→客户端”，应用↔驱动方向则写“应用→驱动”/
“驱动→应用”。

## 目标要求

- 1 Mbps 双向限速、卷已经是 NTFS 时，开 cache 的盘符出现时间不超过关 cache 的
  同场景时间。
- 挂载窗口内的 **客户端→服务端** 字节不再被缓存块粒度或 readahead 放大。
- **仅限制 服务端→客户端** 时 cache 的现状（服务端→客户端字节更少）在修复后
  仍然成立。
- 原结论“cache 写放大导致变慢”只是基于挂载时间和链路字节的假设，首轮先通过
  磁盘抓包和网络抓包验证，不预设根因。

## 当前实现前提（2026-12-03）

以下事实按当前 `cache/src` 代码复核，取代本文旧版本里对 32 KiB 块和 pre-write/temp 的描述：

1. 缓存块是 4 KiB（`cache/src/config.rs:48` 的 `block_size_bytes: 4 * 1024`），不是 32 KiB。
2. 前台读未命中仍走整块 `LoadRemote`：`cache/src/cache/orchestration/foreground.rs` 和
   `cache/src/cache/state/actions.rs` 的 `ReadBlockAction::LoadRemote` 都还在；右侧读的
   统一执行函数 `execute_right_read` 也还在 `cache/src/cache/execution.rs`。一次远端读会带
   readahead 窗口，窗口按 `block -> 4x -> configured` 爬坡；默认 `4 KiB -> 16 KiB -> 32 KiB`
   （`cache/src/cache/mod.rs` 的 `readahead_window`）。因此小元数据读仍可能被放大到 16/32 KiB。
3. 写路径不再做 RMW：resident 命中时直接 patch；resident 未命中时不读远端，把本次写的实际
   字节范围提交给 `flush`（`cache/src/cache/orchestration/planning.rs` 的
   `WriteBlockAction::SubmitFlush`）。旧 `pre_write`、`temp`、
   `drain_pre_write_to_temp`、`materialize_pre_write_*`、`flush_active_temp` 均已删除。
4. `flush` 是唯一的脏数据层和远端写出口，按范围合并、TTL 和最老优先派发
   （`cache/src/flush/mod.rs`）；回写粒度是提交范围，不是固定整块。
5. 只读盘强制 cache 时只读块；readahead 仍会按上面的窗口放大读请求。

因此，首轮数据里的“32 KiB 块回写把 139 KiB 放成约 688 KiB”只说明旧实现；当前实现下
**客户端→服务端** 的写放大来源只剩 `flush` 的范围合并与 TTL，读放大来源是 readahead。
需要在新实现上重跑矩阵才能判断原问题是否仍然存在。

## 首轮实测（2026-11-25，旧实现）

以下数据来自旧实现（32 KiB 块 + `pre_write`/`temp` RMW），只用于对照，不代表当前代码。

1 Mbps 双向限速、卷已经是 NTFS 时，开 cache 比关 cache 更晚出现盘符：

| 场景 | cache=false | cache=true |
| --- | ---: | ---: |
| 仅限制 服务端→客户端 1 Mbps，干净 NTFS | 572 ms | 406 ms |
| 双向 1 Mbps，干净 NTFS | 763 / 681 ms | 2262 ms |
| 双向 1 Mbps，脏 NTFS 镜像 | 760 / 821 ms | 1480 / 1670 ms |

（指标：`Get-Disk` 出现磁盘 1 → NTFS 卷与盘符出现；vm_win11 + rust-cli，
2 GiB 文件盘，每轮恢复同一份干净镜像；tc 同时限 `ens36` egress 与 ingress/ifb0。）

挂载窗口内链路字节（干净镜像）：

| 方向 | cache=false | cache=true |
| --- | ---: | ---: |
| 客户端→服务端 | ~90 KB | ~505 KB |
| 服务端→客户端 | ~81 KB | ~51 KB |

当时（旧实现）的解释：

以下旧实现细节只用于解释首轮数据，相关结构和文件现已删除。

1. 旧实现缓存块为 32 KiB（旧版 `cache/src/config.rs`）。4 KiB 的 NTFS 元数据读会整块
   `LoadRemote`（`foreground.rs` 的 `ReadBlockAction::LoadRemote`）。
2. 小写先合并进 pre-write；块没写满时，物化要 `execute_right_read` 把整块读回、
   覆盖后写 temp（`worker.rs` 的 `drain_pre_write_to_temp` /
   `materialize_pre_write_*`），即 read-modify-write。
3. 脏块按 32 KiB 回写（`flush_active_temp`），挂载期间的小写全部放大成整块写。
4. 1 Mbps 上 32 KiB ≈ 0.26 s；一次 RMW ≈ 0.5 s。挂载的元数据写是同步/有序的，
   盘符要等这些写完成，于是可能被 **客户端→服务端** 链路拖慢。
5. 仅限制 服务端→客户端时 cache 反而略快：32 KiB 块覆盖多次 4 KiB 读，
   服务端→客户端字节更少。

以上 1–5 是当时基于旧实现的待验证假设，不能仅凭挂载时间和总字节数定论。特别是：

- “仅限制 服务端→客户端”下 cache 仍更快，说明该场景没有暴露出
  **客户端→服务端** 的写放大；
- 需要确认慢的到底是“客户端本地排队/处理”，还是“客户端→服务端链路传输”，
  不能把两个方向混在一起。

## 首轮实测结论（2026-11-25，旧实现）

以下数据均在旧实现上测得，只用于对照；当前实现需重跑。

完整环境、表格和抓包对齐见
[cache-slow-link-direction-2026-11-25.md](../validation/cache-slow-link-direction-2026-11-25.md)。

3 轮中位数的 `vol`（轮询开始到 NTFS 可见）和 `vol-disk`（磁盘出现到 NTFS 可见）：

| 场景 | cache=false `vol` | cache=true `vol` | cache 差值 |
| --- | ---: | ---: | ---: |
| 仅限制 服务端→客户端 1 Mbps，干净 NTFS | 11.03 s | 9.65 s | −1.38 s |
| 仅限制 客户端→服务端 1 Mbps，干净 NTFS | 7.11 s | 9.13 s | +2.02 s |
| 双向 1 Mbps，干净 NTFS | 11.73 s | 13.26 s | +1.53 s |
| 双向 1 Mbps，脏 NTFS | 10.03 s | 11.15 s | +1.12 s |

链路字节确认了方向：

- cache=true 把客户端→服务端的 `WriteAt` 从约 139 KB 放大到约 688 KB
  （4.5–5 倍），写请求全是 32 KiB 整倍数；
- 服务端→客户端的读字节从约 636 KB 降到约 558 KB；
- 因此只限制服务端→客户端时 cache 仍更快，只限制客户端→服务端时 cache 变慢；
- 系统侧 `Media::read_locked` / `write_locked` 在 cache=true 时只有约 6–10 µs，
  旧实现中等待发生在 cache worker 的块加载、RMW 物化和回写，不在系统 I/O 调用里。

本轮环境里双向限速的代价是 11%–13%，不是旧记录里的约 3 倍；当时的修复目标按
“客户端→服务端写粒度/RMW”收窄。当前实现已取消 RMW，这一结论需要用新数据复核。

### 识别阶段写入的 NTFS 结构

用 `tools/analyze_ntfs_writes.py` 把 29 笔系统写映射到镜像后：

- 139,264 字节全部是 NTFS 元数据，没有用户数据；
- `$LogFile` 17 笔 / 73,728 字节（52.9%），内容是 `RSTR` / `RCRD` 日志页；
- `$MFT` 3 笔 / 28,672 字节（20.6%），覆盖系统记录 0–11、24–35 和 36–39；
- `$Secure` 12,288 字节、`$Bitmap` + `$MFT:$BITMAP` 12,288 字节；
- `System Volume Information` 的 `$INDEX_ROOT` 新增 `IndexerVolumeGuid`
  （记录 38，76 字节 UTF-16 GUID），同目录 `WPSettings.dat` 为记录 37；
- 7 笔 / 28,672 字节（20.6%）与格式化基线逐字节相同，是纯元数据回写；
- 脏镜像只有 15 笔 / 65,536 字节，`$LogFile` 占 75%，没有新建文件、没有
  `$Secure` / `$Bitmap:$DATA` 写入。

因此旧实现中 cache 放大的是 **4 KiB 分散元数据写**，不是文件内容；32 KiB 块回写把
139 KiB 放成约 688 KiB。

### 只读盘：默认旁路与强制 cache

默认行为下只读 claim code 挂载同一镜像，双向 1 Mbit/s，各 7 轮：

- `cache=false`：`vol` 中位数 7.86 s，`vol-disk` 2.48 s；
- `cache=true`：`vol` 中位数 8.15 s，`vol-disk` 2.51 s；
- `cache=true` 时挂载输出固定 `read_only=true, cache_enabled=false`；
- 两组 pcap 完全一致：40 笔 `ReadAt`、352,768 逻辑字节、344,045 frame 字节、
  0 笔 `WriteAt`。

默认只读盘确实旁路 cache，`cache=true` 不会拖慢识别。

新增 `auth ... rocache=true` 强制只读盘走 cache 后，同一镜像、双向 1 Mbit/s：

- 旁路 8 轮：`vol` 中位数 8.67 s，`vol-disk` 2.52 s；
- `rocache=true` 7 轮：`vol` 中位数 9.76 s，`vol-disk` 3.23 s；
- 输出变为 `read_only=true, cache_enabled=true`，`WriteAt` 仍为 0；
- pcap 从 41 笔小读（356,864 逻辑字节、348,166 frame 字节）变成 13 笔
  32 KiB 读（425,984 逻辑字节、426,309 frame 字节），多取 19.4% 逻辑字节 /
  22.4% wire 字节。

结论：只读盘强制 cache 会变慢约 1.09 s（12.6%），`vol-disk` 慢 0.71 s（28.3%）；
多出的 78 KB 在 1 Mbit/s 上约 0.62 s，和差值吻合。慢因是 32 KiB 读块对分散
NTFS 元数据的过度读取，不是写回。

### cache 开 + 压缩开/关对照

同一镜像、双向 1 Mbit/s、cache=true：

| 场景 | 压缩 | `vol` 中位数 | `vol-disk` 中位数 |
| --- | --- | ---: | ---: |
| 读写盘 | 关 | 11.61 s | 5.85 s |
| 读写盘 | 开 | 5.83 s | 0.35 s |
| 只读盘 + rocache=true | 关 | 9.11 s | 2.98 s |
| 只读盘 + rocache=true | 开 | 6.54 s | 0.22 s |

压缩协商 `selected=3`。wire 字节：

- 读写盘：写 688,905 → 14,779 frame 字节；读 557,845 → 19,071；
- 只读盘：读 426,309 → 17,804；写始终 0。

压缩把 wire 压到 2%–4%，`vol-disk` 压到 4%–7%；`Get-Disk` 出现时间基本不变。
结论：慢链路上压缩对识别阶段的收益远大于 cache 块大小；旧实现的 32 KiB 过度读取
仍然存在，但压缩后大多数块是 solid/zstd 小块，wire 成本很低。当前实现是 4 KiB 块 +
最多 32 KiB readahead，需在新实现上重测。

## 诊断计划（已落地）

### 1. rust-cli 磁盘抓包

在 `rust-cli` 的 `debug` 命令上增加运行时开关：

```text
debug capture start [path=C:\Temp\yumedisk-diskcap-<timestamp>.ydcap]
debug capture stop
debug capture status
debug
```

抓包实现放在 `rust-cli` 自己的 `TracingMedia` 装饰器里，只包网络盘，不进入
`BackendRust` 或 `host-media` 的公共接口，`tauri-client` 不感知。

抓包点：

- `Media::read_locked`
- `Media::write_locked`

记录的是 AppKernel/SCSI 交给介质的**系统读写请求**；cache 内部的 `LoadRemote`、
readahead 和 `flush` 派发不在这里记录，之后通过网络抓包对比。

每条记录至少包含：

- 序号
- target id
- 操作：read / write
- 起始偏移
- 数据长度
- 数据内容
- 返回状态
- **开始时间**（Unix epoch 纳秒）
- **结束时间**（Unix epoch 纳秒）
- **耗时**（纳秒）
- 当前介质路径：Direct / CachedRw，以及 cache_enabled

时间字段同时使用墙钟和单调时钟：墙钟用于和 pcap 的 `frame.time_epoch` 对齐，
单调时钟用于计算耗时，避免系统时间调整影响结果。

文件格式用二进制 `.ydcap`，不把大块数据塞进 JSONL：

```text
Header: magic "YDCAP1", version, record_size, flags
Record: seq, target_id, op, status,
        start_unix_ns, end_unix_ns, start_mono_ns, duration_ns,
        offset, length, payload_len, payload bytes
```

写入端用带锁的 `BufWriter`；如果实测发现每笔同步落盘影响时序，再改成先写内存
缓冲，停止时一次性落盘。

### 2. 网络抓包

在服务端 `vm_debian` 抓 `ens36`：

```bash
tcpdump -i ens36 -s 0 -w /tmp/yumedisk-cache.pcap
```

- 只抓测试 storer 的 host/port，减少无关流量；
- 记录抓包开始/结束墙钟时间，和磁盘抓包对齐；
- 优先使用 `zydn://` 明文测试 URL，这样 pcap 里能直接看到 `ReadAt` /
  `WriteAt` 的业务 opcode；如果只能走 `zydns://`，pcap 只能统计 TCP 字节和
  时序，opcode 需要服务端应用日志或 TLS key log，这一限制要在报告中写明。

离线过滤：

- 过滤 TCP payload 非空的包；
- 解析协议头，只保留 `ReadAt (0x10)` 和 `WriteAt (0x11)` 的请求/响应；
- 去掉 Hello、心跳、SessionOpen / Describe / Pause / Resume、
  CompactRenegotiate、关闭通知等控制帧；
- 输出中间 CSV：

```text
frame_time_epoch, direction, opcode, offset, length, wire_bytes, tcp_payload_bytes
```

`direction` 固定写 `C→S` / `S→C`，不写裸“上行/下行”。

### 3. 测试矩阵

每个场景先记录限速方向，避免再次出现方向歧义：

1. 仅限制 服务端→客户端 1 Mbps，干净 NTFS，cache=false / true；
2. 仅限制 客户端→服务端 1 Mbps，干净 NTFS，cache=false / true；
3. 双向 1 Mbps，干净 NTFS，cache=false / true；
4. 双向 1 Mbps，脏 NTFS 镜像，cache=false / true。

每个场景：

- 记录 `Get-Disk` 出现磁盘 1、NTFS 卷、盘符的时间；
- 同步开 rust-cli 磁盘抓包和服务端 pcap；
- 每个场景至少 3 轮；
- 记录 cache 配置（块大小、readahead、flush 参数等）和限速方向。

### 4. 初步分析要回答的问题

1. cache=true 在双向限速下多出来的时间发生在哪个阶段：盘符出现前、NTFS 识别，
   还是盘符出现后？
2. 磁盘抓包里 cache=true 的请求数、逻辑字节数和 cache=false 差多少？
3. 网络 pcap 里，`客户端→服务端` 的 `WriteAt` 是否被 `flush` 合并窗口放大；是否存在
   同一范围先读后写的请求对？
4. cache=true 的额外 `客户端→服务端` 请求来自 `flush` 写回、读未命中，还是
   readahead？
5. **仅限制 服务端→客户端** 时，cache=true 是否不再变慢；如果仍然变慢，说明
   问题不只在写回方向，需要重新检查读路径或本地调度。
6. 用磁盘抓包时间 vs pcap 包时间，判断耗时主要在客户端本地排队，还是链路传输/
   服务端处理。

## 工作内容

1. 已确认现场限速方向：同时记录限速方向（`服务端→客户端` / `客户端→服务端` /
   `双向`）、cache 开关和盘符出现时间。
2. 已在 `rust-cli` 增加 `debug capture` 和 `.ydcap` 记录，记录系统读写请求的
   操作、偏移、长度、数据和开始/结束时间。
3. 已完成同步抓服务端 pcap、按 `ReadAt` / `WriteAt` 过滤、和磁盘抓包对齐。
4. 已完成初步分析，当时确定问题方向是客户端→服务端写放大；旧实现下没有改
   `cache` 代码。
5. 如果在新实现上重跑后结论仍指向缓存块大小、readahead 或 `flush` 回写，再按下面
   「实现细节」选定一种修复，只保留该实现。
6. 用同一套环境重跑「首轮实测」的两张表，并记录新数据。

## 实现细节

候选修复方向（未定，选定一种后删除其余方向）：

- 慢链路按块大小或 readahead 窗口调节：`block_size_bytes` 保持 4 KiB，按 B_hat 收窄 readahead；
- 小写走写穿 / 满块再回写；当前 `flush` 已只提交实际范围，若仍有合并放大，再调 TTL 或派发门槛；
- 挂载识别阶段临时旁路 cache，识别完成再切回。

涉及位置：

- `cache/src/config.rs:48`：`NetworkCacheDefaults::block_size_bytes` 默认 4 KiB，是块大小的唯一配置来源；同文件 `readahead_bytes` 默认 32 KiB。
- `cache/src/cache/mod.rs`：`readahead_window` 把窗口从 `block` 抬到 `4x`，再到 `configured`。
- `cache/src/cache/orchestration/foreground.rs` 与 `cache/src/cache/state/actions.rs`：
  `ReadBlockAction::LoadRemote` 仍按块读，未命中时带 readahead 长度。
- `cache/src/cache/orchestration/planning.rs`：resident miss 的写把实际字节范围提交
  `flush`，不读远端、不做 RMW。
- `cache/src/flush/mod.rs`：`flush` 是唯一脏数据层，按范围合并和派发远端写。

块大小、readahead 窗口和 `flush` 的块内范围都来自同一个 `block_size_bytes`；`flush` 回写
粒度由提交范围决定，不再是固定整块。

## 测试工作

- 复现环境：vm_win11 客户端 + vm_debian 服务端，2 GiB 网络盘，NTFS 卷，每轮
  恢复同一份干净镜像；tc 同时限 `ens36` egress 与 ingress/ifb0。
- 指标：`Get-Disk` 出现磁盘 1 → NTFS 卷与盘符出现的时间；同时统计挂载窗口内
  客户端→服务端、服务端→客户端字节。
- 抓包：每个场景同时保存 `.ydcap` 和 pcap，记录开始/结束时间。
- 用例：仅限制 服务端→客户端 1 Mbps + 干净 NTFS、仅限制 客户端→服务端 1 Mbps
  + 干净 NTFS、双向 1 Mbps + 干净 NTFS、双向 1 Mbps + 脏 NTFS 镜像，各按
  「首轮实测」表的轮次记录。
- 修复后与「首轮实测」两张表对比，确认双向限速下 cache=true 不慢于 cache=false，
  且仅限制 服务端→客户端 场景的 cache 收益仍在。

复现命令（参考）：

```bash
# vm_debian
tc qdisc add dev ens36 root tbf rate 1mbit burst 32kbit latency 400ms
modprobe ifb numifbs=1; ip link set ifb0 up
tc qdisc add dev ens36 handle ffff: ingress
tc qdisc add dev ifb0 root tbf rate 1mbit burst 32kbit latency 400ms
tc filter add dev ens36 parent ffff: protocol ip u32 match u32 0 0 \
    action mirred egress redirect dev ifb0
```

## 开发原则

1. 极简核心：只改 cache 决定块大小和写回粒度的这一条路径，先做通一个方向
   （例如慢链路降块），不同时铺开三种方案。UI 部分本轮不涉及。
2. 激进更新：选定方向后直接替换现有 4 KiB 块 + readahead + `flush` 范围派发逻辑，
   不保留旧行为与开关并存的第二条路径。
3. 单一来源：块大小只有 `NetworkCacheDefaults::block_size_bytes` 一个持有者，
   读整块、readahead 窗口和 `flush` 范围都按它算，不各自缓存一份。
4. 边界检查：慢链路判定和块大小选择在 cache 配置入口一次算清，worker 内部不
   重复判断链路状态。
5. 结构重构与层次依赖：改动限制在 `cache` crate 内部，块选择职责不上移到
   `host-media` 或 `BackendRust`；不新增中转层。
6. 删除优先：修复方向确定后，删除不再使用的整块读写分支或旁路分支，不叠加
   新旧两套。
7. 测试覆盖：补慢链路下 4K 小写、块边界、readahead 窗口和 `flush` 范围覆盖的
   测试；原有 cache 读写测试继续通过。
8. 文档跟随实现：实现后同步 `docs/projects/cache/` 里块大小、readahead 和写回路径
   的描述；本文只记录待办。
9. 语言风格：本文档和代码注释沿用 cache / resident / flush / readahead 等现有术语，
   写具体动作和可观察结果，不新增比喻性说法。
10. 诊断工具与修复分离：`debug capture`、pcap 解析脚本和 cache 修复不放在
    同一个改动里；抓包工具先独立完成并验证，再依据数据改 cache。

轮次级约束：本文只记录待办；改动 `cache` 代码时同步 `docs/projects/cache/`
的块大小、readahead 和 `flush` 描述。
