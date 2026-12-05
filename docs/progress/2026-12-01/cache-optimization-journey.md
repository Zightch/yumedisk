# YumeDisk cache 优化历程（2026-11-17 → 2026-12-06）

状态：工作回顾，不是执行中的 TODO。资料来自本项目四个 Claude 会话文件与 git 提交；
文中每个日期、数字和提交号都能回溯到对应会话或提交。最后更新 2026-12-05，
12-02 之后的合并、审计与生命周期工作见第 10 节。

## 目录

- [1. 阅读说明](#1-阅读说明)
  - [1.1 时间与方向约定](#11-时间与方向约定)
  - [1.2 指标定义](#12-指标定义)
  - [1.3 会话索引](#13-会话索引)
  - [1.4 更早的主线：压缩 v2/v3 与停走机制（11-08 → 11-15）](#14-更早的主线压缩-v2v3-与停走机制11-08--11-15)
- [2. 起点：四个独立现象汇成一条线（11-17 → 11-24）](#2-起点四个独立现象汇成一条线11-17--11-24)
  - [2.1 开缓存写入后拔出丢数据（11-17）](#21-开缓存写入后拔出丢数据11-17)
  - [2.2 “缓存中”徽标的两次修正（11-18、11-22）](#22-缓存中徽标的两次修正11-1811-22)
  - [2.3 慢链路 TODO 的三次进出（11-18 → 11-20）](#23-慢链路-todo-的三次进出11-18--11-20)
  - [2.4 为 cache 改造铺路的重构（11-19 → 11-25）](#24-为-cache-改造铺路的重构11-19--11-25)
  - [2.5 为什么 11-25 才是 cache 优化的起点](#25-为什么-11-25-才是-cache-优化的起点)
- [3. 第一阶段：把“慢”定性成方向（11-25）](#3-第一阶段把慢定性成方向11-25)
  - [3.1 先统一方向术语](#31-先统一方向术语)
  - [3.2 测量工具：磁盘抓包与 NTFS 归属](#32-测量工具磁盘抓包与-ntfs-归属)
  - [3.3 首轮矩阵结果](#33-首轮矩阵结果)
  - [3.4 识别阶段的 29 笔写到底是什么](#34-识别阶段的-29-笔写到底是什么)
  - [3.5 只读盘：默认旁路与强制 cache 对照](#35-只读盘默认旁路与强制-cache-对照)
  - [3.6 压缩对照](#36-压缩对照)
  - [3.7 阶段结论](#37-阶段结论)
- [4. 第二阶段：正式矩阵与公网通道（11-26 → 11-30）](#4-第二阶段正式矩阵与公网通道11-26--11-30)
  - [4.1 只读诊断与抓包能力](#41-只读诊断与抓包能力)
  - [4.2 8 配置 × 5 链路矩阵](#42-8-配置--5-链路矩阵)
  - [4.3 图片预览实验](#43-图片预览实验)
  - [4.4 全局 4 KiB 块的对照结果](#44-全局-4-kib-块的对照结果)
  - [4.5 矩阵执行结果](#45-矩阵执行结果)
- [5. 第三阶段：方案定稿与第一批改造（11-30）](#5-第三阶段方案定稿与第一批改造11-30)
  - [5.1 旧假设为什么失效](#51-旧假设为什么失效)
  - [5.2 方案 A / B / C / D](#52-方案-a--b--c--d)
  - [5.3 收敛成最小改动](#53-收敛成最小改动)
  - [5.4 传输层先改：u16 → u32、单帧 64 KiB](#54-传输层先改u16--u32单帧-64-kib)
  - [5.5 七项增量改造](#55-七项增量改造)
- [6. 第四阶段：flush 成为唯一脏数据层（12-01 上午）](#6-第四阶段flush-成为唯一脏数据层12-01-上午)
  - [6.1 设计讨论：单一权威来源](#61-设计讨论单一权威来源)
  - [6.2 flush 的 8 点要求](#62-flush-的-8-点要求)
  - [6.3 实现与删除](#63-实现与删除)
  - [6.4 三处与计划不同的取舍](#64-三处与计划不同的取舍)
  - [6.5 回归结果](#65-回归结果)
  - [6.6 新暴露的问题：L3 压缩关慢 +225 ms](#66-新暴露的问题l3-压缩关慢-225-ms)
- [7. 第五阶段：读路径整段下发（12-01 中午）](#7-第五阶段读路径整段下发12-01-中午)
  - [7.1 根因：跨块读被拆成每块一次往返](#71-根因跨块读被拆成每块一次往返)
  - [7.2 设计与拍板](#72-设计与拍板)
  - [7.3 实现与线上请求数](#73-实现与线上请求数)
  - [7.4 收益为什么只有 45 ms](#74-收益为什么只有-45-ms)
  - [7.5 重新定义链路：L3 / L4](#75-重新定义链路l3--l4)
- [8. 第六阶段：预取梯子（12-01 下午）](#8-第六阶段预取梯子12-01-下午)
  - [8.1 三版梯子](#81-三版梯子)
  - [8.2 L3 / L4 对比](#82-l3--l4-对比)
  - [8.3 结论与未决点](#83-结论与未决点)
- [9. 全链条数据汇总](#9-全链条数据汇总)
- [10. 第七阶段：合并、审计与生命周期（12-02 → 12-06）](#10-第七阶段合并审计与生命周期12-02--12-06)
  - [10.1 12-02：cache 分支合入 master](#101-12-02cache-分支合入-master)
  - [10.2 新旧对比：识别没有退化，预览大幅变快](#102-新旧对比识别没有退化预览大幅变快)
  - [10.3 收敛为干净代码（04de8a90）](#103-收敛为干净代码04de8a90)
  - [10.4 12-03：五轮审计](#104-12-03五轮审计)
  - [10.5 12-04：关闭与暂停生命周期](#105-12-04关闭与暂停生命周期)
  - [10.6 12-05：评审判定的落实](#106-12-05评审判定的落实)
  - [10.7 12-05/06：等待可结束性（进行中）](#107-12-0506等待可结束性进行中)
  - [10.8 当前判断](#108-当前判断)
- [11. 提交与分支状态](#11-提交与分支状态)
- [12. 当前状态与未完成事项](#12-当前状态与未完成事项)
- [13. 附录](#13-附录)
  - [13.1 关键提交索引](#131-关键提交索引)
  - [13.2 相关文档索引](#132-相关文档索引)
  - [13.3 测试数量变化](#133-测试数量变化)

---

## 1. 阅读说明

### 1.1 时间与方向约定

- 日期均为 2026 年本地日期，跨零点的提交按 git 记录的时间标注。
- 公共文档不写裸“上行/下行”，统一写物理方向：
  - **客户端→服务端**：请求、写数据、控制帧从客户端发出。
  - **服务端→客户端**：响应、读数据、通知从服务端发出。
- 子项目可以保留自己的视角定义，但必须在该子项目文档里先写清楚。

### 1.2 指标定义

| 指标 | 含义 |
| --- | --- |
| `T_recognition` / `vol-disk` | `Get-Disk` 首次看到磁盘 → 盘符出现且 `Get-Volume` 报出 NTFS |
| `T_auth_to_ntfs` / `auth→volume` | 发出 auth → NTFS 卷可见，覆盖整个挂载过程 |
| `read_overfetch` | 网络读逻辑字节 / 系统读逻辑字节 |
| `write_wire_amp` | 网络写 wire 字节 / 系统写逻辑字节 |
| `body/logical` | 压缩后协议 body 字节 / 请求逻辑字节 |
| `wire/logical` | 完整 frame 字节 / 请求逻辑字节 |

### 1.3 会话索引

本项目的四个 Claude 会话文件（目录 `C:\Users\Zightch\.claude\projects\C--Users-Zightch-Desktop-driver`）：

| 会话 | 文件 | 时间范围 | 与 cache 优化的关系 |
| --- | --- | --- | --- |
| yumedisk会话2 | `29c0a368-…jsonl` | 11-15 09:20 → 11-21 13:46 | 安全弹出、会话关闭卡死/蓝屏、alpha6.2。提出“系统缓存 vs 应用缓存”的所有权模型，是 cache 语义讨论的源头 |
| yumedisk会话3(gpt) | `08f1f36c-…jsonl` | 11-24 12:01 → 11-25 13:59 | 介质 worker / mmap / 页直接交付的所有权审计与修复。cache 用的介质路径在这轮定稿 |
| yumedisk会话1 | `6349f17f-…jsonl` | 11-08 12:33 → 12-01 15:31 | 主线。压缩 v2/v3、停走协议、全量审计、cache 优化全过程 |
| 本会话 | `7e45d2d2-…jsonl` | 12-01 15:27 → 现在 | 读取上述会话与提交，整理本文 |

会话 1 中的阶段划分（按会话里的用户请求）：

| 时间 | 内容 |
| --- | --- |
| 11-08 → 11-15 | 压缩 v2/v3 定稿、CPU/内存评测、pause/resume/重协商协议、alpha6.1 |
| 11-16 → 11-21 | 串行化问题、全项目原则审计、子代理修复 |
| 11-22 → 11-24 | locked 路径探索、文件盘 mmap、SharedMemory 移除 |
| 11-25 → 11-30 | cache 慢链路定性、正式矩阵、方案定稿 |
| 12-01 | 4 KiB 改造、flush 统一、读路径整段下发、预取梯子 |

### 1.4 更早的主线：压缩 v2/v3 与停走机制（11-08 → 11-15）

cache 优化不是孤立开始的，它继承了压缩主线留下的三个前提：

1. **compact v2/v3 与运行时重协商**：会话上线，增加 `pause`/`resume` 控制帧，
   压缩协商从 open 中拆出，改成独立业务类型；重协商后，队列里已压缩的帧解压回
   raw，之后进入队列的请求按新策略压缩。
2. **压缩收益已被量化**：平均压缩率约 50%–60%，CPU 与内存占用不高；但 200 ms
   窗口下的瞬时压力仍被记录，后来在 11-14 按“保留意见”暂停，
   归档在 `docs/tmp/archive/2026-11-14-cache-cpu-pressure/`。
3. **alpha6.1 发布**：驾驶这个版本的用户开始反馈“开 cache 后识别文件系统变慢”，
   这是 cache 线的直接起点。

---

## 2. 起点：四个独立现象汇成一条线（11-17 → 11-24）

### 2.1 开缓存写入后拔出丢数据（11-17）

会话 2 里你描述的现象：

> tauri-client 的网络盘开缓存写入文件，等“缓存中”标志消失后直接拔出再挂载，
> 文件实际没有写入，或者只写了一半。

这引出两条长期约定：

- **系统缓存不属于应用**：SCSI 驱动上报可移动介质与策略页，写缓存锁死为 0
  （WCE=0，MODE SELECT 拒绝），默认“快速删除”。系统不持有脏数据，写入尽快交给应用。
- **app-owned 语义**：应用接收并 ack 就代表 SRB 完成，不追到远端；
  安全弹出只要求把系统还没写下的脏块交给应用，剩下的由应用负责。
  这条语义后来直接决定了“同步中”状态和 cache 的生命周期。

11-18 至 11-19 在会话 2 里继续细化：系统弹出目标感知、冷拔与安全弹出分开、
“同步中”徽标、停止按钮、staging 独立接纳区。最后按分析收敛为：
STOP 后驱动先压住 stop、排空写再上报；应用最多 3 s 捞走 staging，驱动最多等 5 s。

### 2.2 “缓存中”徽标的两次修正（11-18、11-22）

**第一次（11-18，会话 1）**：徽标有时一直亮，系统却没有读写和网络活动。
你要求先把判定简化成“cache 还有脏数据没写出去”，去掉 `last_write_activity_ms`；
闪烁交给 UI 平滑，cache 只报告当前状态。当天记录了探针方案，但没有立即改代码。

**第二次（11-22，会话 1）**：全量重构后，cache 关闭的网络盘一写文件也亮“缓存中”。
根因是徽标和弹出保护共用 `has_unflushed_writes()`，该函数把 BackendRust
`pending_write_fragments` 也算进去，而每条写都会经过 staging。
修复提交 `d6d249ad`：

- `cache_dirty()` 只表示媒体 cache 自身是否还有脏数据，磁盘卡片只用它；
- `has_unflushed_writes()` 继续表示“cache 脏数据 + staging 积压”，供弹出/退出保护。

这条修复确立了后来的原则：**显示状态和数据安全判断不能共用同一个聚合值**。

### 2.3 慢链路 TODO 的三次进出（11-18 → 11-20）

| 日期 | 提交 | 动作 |
| --- | --- | --- |
| 11-18 | `500ef790` | 第一次记录：1 Mbit 下开 cache 识别变慢，32 KiB 块放大与 pre-write RMW；同时记录“缓存中”卡住的分析 |
| 11-19 | `1cd5e3a0` | 被当成“已完成”的旧记录删除；徽标语义已实现，慢链路观察已写进 progress |
| 11-20 | `c707aa67` | 你要求单独还原；按 `500ef790` 的内容恢复 `docs/tmp/todo-network-cache-slow-link.md` |

TODO 里当时抓到的数字（1 Mbps 双向、2 GiB NTFS、rust-cli）：

| 场景 | cache=false | cache=true |
| --- | ---: | ---: |
| 仅限服务端→客户端 1 Mbps，干净 NTFS | 572 ms | 406 ms |
| 双向 1 Mbps，干净 NTFS | 763 / 681 ms | 2262 ms |
| 双向 1 Mbps，脏 NTFS | 760 / 821 ms | 1480 / 1670 ms |

链路字节：

| 方向 | cache=false | cache=true |
| --- | ---: | ---: |
| 客户端→服务端 | ~90 KB | ~505 KB |
| 服务端→客户端 | ~81 KB | ~51 KB |

当时列出的 5 条假设（32 KiB 块整块拉取、pre-write 物化 RMW、脏块整块回写、
1 Mbps 上 32 KiB ≈ 0.26 s、只限下行时 cache 仍更快）都写了“待验证”，
并在 11-25 用抓包逐条核对。

### 2.4 为 cache 改造铺路的重构（11-19 → 11-25）

cache 改造开始前，介质路径和项目规则先被整理过一遍：

| 日期 | 工作 | 对 cache 的影响 |
| --- | --- | --- |
| 11-19 → 11-21 | 按 9 条开发原则做两轮全项目审计，子代理并行修复 | 确定“单一来源”“删除优先”“极简核心”等规则，后来成为 flush 统一的设计依据 |
| 11-22 | locked 路径探索：`protogenetic_memory_media`、计时探针、读写队列深度实验 | 证明瓶颈在可移动介质/适配器，不在 cache；cache 的 4 KiB 改造不碰这条路径 |
| 11-24 | 文件盘 mmap、页直接交付、移除 SharedMemory、页锁改成按需 | 介质实现统一到页交付与 `read_locked`/`write_locked` 两条常规路径；cache 右侧仍是 `DiskSession`/`AtIo`，不受介质实现影响 |
| 11-24 → 11-25 | 会话 3：介质请求所有权审计，修 worker 停止丢唤醒、映射页异常、reset 后旧直写、迟到 DIRECT ACK、每盘独立 worker | 介质 worker 的生命周期和 ack 语义定稿，cache 的远端 I/O 不再穿过共享 worker |

会话 3 的结尾（11-25 13:56）合并了 `fix/media-request-ownership` 的四个提交：
`fc58073d`、`658f40b5`、`0c48da36`、`3abe57fc`。一个小时后，会话 1 开始 cache 慢链路定位。

### 2.5 为什么 11-25 才是 cache 优化的起点

11-17 到 11-24 的工作解决了“谁拥有缓存”“徽标显示什么”“介质怎么交付”，
但没有改 cache 的块模型。11-25 你把问题重新定义为：

> 先区分客户端视角和服务端视角的上下行，再做磁盘抓包和网络抓包，
> 用系统读写请求和实际 wire 字节找出慢在哪一段。

从这天起，cache 优化有了可对齐的双侧抓包、NTFS 结构归属和可重复的链路矩阵。

---

## 3. 第一阶段：把“慢”定性成方向（11-25）

### 3.1 先统一方向术语

你指出旧 TODO 的前提和描述互相矛盾：如果“下行”指服务端接收客户端请求，
那只限下行解释不了写放大；而描述里真正慢的是服务端→客户端的回应。
处理方式：

- 客户端子项目：上行 = 客户端→服务端，下行 = 服务端→客户端；
- 服务端子项目：上行 = 服务端→客户端，下行 = 客户端→服务端；
- 其他公共文档禁止裸写“上行/下行”，一律写物理方向。

提交 `fd825266` 把这个约定写进文档，并同时定义了抓包计划。

### 3.2 测量工具：磁盘抓包与 NTFS 归属

`ad080beb` 增加了三件工具：

1. **`rust-cli debug capture start|stop|status`**
   - `TracingMedia` 只包网络盘，记录 `Media::read_locked`/`write_locked`；
   - `.ydcap` 二进制：24 字节文件头 + 72 字节记录头 + payload；
   - 每条记录含序号、target、操作、偏移、逻辑长度、数据、墙钟起止时间、单调时钟、耗时；
   - cache 内部块加载、RMW、回写不进入 `.ydcap`，保证看到的是系统请求。

2. **`tools/analyze_yumedisk_io.py`**
   - 解析 `.ydcap` 与 classic pcap，重组 TCP 流，跳过 `YDHL` Hello；
   - 只保留 `ReadAt (0x10)` / `WriteAt (0x11)`；
   - 输出方向、请求数、逻辑字节、frame 字节、长度分布、RMW 候选；
   - 磁盘侧 64/128 KiB 读被 `raw_limit_bytes=61440` 拆片后，与 pcap 的 `ReadAt` 数量对齐。

3. **`tools/analyze_ntfs_writes.py`**
   - 解析 MBR、boot sector、`$MFT` 数据 run 和所有常驻属性；
   - 把每笔写映射到文件/属性与 MFT 记录；
   - 解码 `FILE` / `INDX` / `RCRD` / `RSTR` payload。

同时 `rust-cli` 增加 `auth ... rocache=true`：只读盘也走 `CachedRw`，
写入口仍按 `read_only` 拒绝，用于对照“只读强制 cache”的读放大。

### 3.3 首轮矩阵结果

环境：`vm_win11` + `rust-cli`，`vm_debian` + storer whole 模式，2 GiB MBR+NTFS 镜像放 tmpfs，
`ens36` 1 Mbit/s 单/双向限速，每格 3 轮。

`vol`（轮询开始→NTFS 可见）与 `vol-disk`（磁盘出现→NTFS 可见）中位数：

| 场景 | cache=false `vol` | cache=true `vol` | 差值 | cache=false `vol-disk` | cache=true `vol-disk` |
| --- | ---: | ---: | ---: | ---: | ---: |
| 仅限服务端→客户端 1 Mbps，干净 | 11.03 s | 9.65 s | −1.38 s（−12.5%） | 5.21 s | 4.44 s |
| 仅限客户端→服务端 1 Mbps，干净 | 7.11 s | 9.13 s | +2.02 s（+28.4%） | 1.14 s | 3.66 s |
| 双向 1 Mbps，干净 | 11.73 s | 13.26 s | +1.53 s（+13.0%） | 5.83 s | 7.94 s |
| 双向 1 Mbps，脏镜像 | 10.03 s | 11.15 s | +1.12 s（+11.2%） | 4.88 s | 5.92 s |

链路 `WriteAt` 字节（3 轮中位）：

| 场景 | cache | 客户端→服务端写逻辑字节 | 32 KiB 整倍数写请求 |
| --- | --- | ---: | ---: |
| 仅限服务端→客户端 | false | 139,264 | 0 |
| 仅限服务端→客户端 | true | 688,128 | 21 |
| 仅限客户端→服务端 | false | 139,264 | 0 |
| 仅限客户端→服务端 | true | 622,592 | 19 |
| 双向 | false | 139,264 | 0 |
| 双向 | true | 688,128 | 21 |

三条结论：

1. 系统侧读写请求的数量和逻辑字节几乎不变，但客户端→服务端 `WriteAt`
   从约 139 KB 涨到约 688 KB（4.5–5 倍），全部落在 32 KiB 整倍数上。
2. 只限服务端→客户端时 cache 仍更快：94 次小读合并成 31 次 32 KiB 读，
   `服务端→客户端` 字节从约 636 KB 降到约 558 KB。
3. cache 的 `Media` 调用本身只有 6–10 µs，等待发生在 cache worker 的块加载、
   RMW 物化和回写。

### 3.4 识别阶段的 29 笔写到底是什么

干净镜像第一次识别时，客户端共写 29 笔、139,264 字节，全部是 NTFS 元数据：

| 目标 | 笔数 | 字节 | 占比 | 内容 |
| --- | ---: | ---: | ---: | --- |
| `$LogFile:$DATA` | 17 | 73,728 | 52.9% | `RSTR` 重启页 4 笔、`RCRD` 记录页 13 笔 |
| `$MFT:$DATA` | 3 | 28,672 | 20.6% | 记录 0–11、24–35、36–39 |
| `$Secure:$DATA` + 索引 | 3 | 12,288 | 8.8% | 安全描述符流和索引 |
| `$Bitmap:$DATA` + `$MFT:$BITMAP` | 3 | 12,288 | 8.8% | 簇分配位图、MFT 记录位图 |
| `$MFTMirr:$DATA` | 1 | 4,096 | 2.9% | 前 4 个 MFT 记录镜像 |
| `$AttrDef:$DATA` | 1 | 4,096 | 2.9% | 属性定义表 |
| `.:$INDEX_ALLOCATION` | 1 | 4,096 | 2.9% | 根目录索引块 |

其中 7 笔、28,672 字节与格式化基线逐字节相同，是纯元数据回写。
脏镜像只有 15 笔、65,536 字节，`$LogFile` 占 75%。

写放大与用户数据无关：**4 KiB 的 NTFS 元数据写被 32 KiB 的 cache 块整体回写**。

### 3.5 只读盘：默认旁路与强制 cache 对照

| 场景 | `vol` 中位数 | `vol-disk` 中位数 |
| --- | ---: | ---: |
| 只读盘，cache=false | 7.86 s | 2.48 s |
| 只读盘，cache=true（实际旁路） | 8.15 s | 2.51 s |
| 只读盘，cache=false（对照） | 8.67 s | 2.52 s |
| 只读盘，`rocache=true`（强制） | 9.76 s | 3.23 s |

- 默认只读盘在 `host-media` 的 `bind` 里就把 `cache_enabled` 归零，走 Direct；
  两组 pcap 逐项相同。
- 强制 cache 后 `WriteAt` 仍是 0，但读请求从 41 笔小读变成 13 笔 32 KiB 读，
  多取 19.4% 逻辑字节、22.4% wire 字节，`vol-disk` 多 0.71 s。

所以只读强制 cache 的慢因是**读放大**，可写盘的慢因是**写放大**，两者同源：
32 KiB 固定块与 4 KiB NTFS 元数据不匹配。

### 3.6 压缩对照

| 场景 | 压缩 | `vol` | `vol-disk` | 读 wire | 写 wire |
| --- | --- | ---: | ---: | ---: | ---: |
| 读写盘，cache=true | 关 | 11.61 s | 5.85 s | 557,845 | 688,905 |
| 读写盘，cache=true | 开 | 5.83 s | 0.35 s | 19,071 | 14,779 |
| 只读盘，rocache=true | 关 | 9.11 s | 2.98 s | 426,309 | 0 |
| 只读盘，rocache=true | 开 | 6.54 s | 0.22 s | 17,804 | 0 |

压缩把 wire 压到关压缩时的 2%–4%，识别阶段缩短到 4%–7%。
在 1 Mbit/s 这类慢链路上，压缩的收益远大于块大小；但压缩不能消除 cache 的写放大。

### 3.7 阶段结论

1. 慢的方向是**客户端→服务端写路径**，不是服务端→客户端读路径。
2. 证据把问题收到 **块粒度与 read-modify-write**，不是“cache 本身耗 CPU”。
3. 只读强制 cache 时转为读放大，说明问题不是单一路径。
4. 下一步不改代码，先补正式矩阵和图片预览场景。

---

## 4. 第二阶段：正式矩阵与公网通道（11-26 → 11-30）

### 4.1 只读诊断与抓包能力

`ad080beb` 同时把 `rocache` 放进 `NetworkMedia::bind_with_cache_policy`，
默认 `bind` 行为不变，tauri-client 不感知。抓包工具和分析脚本按客户端/服务端
两侧墙钟分别统计，不跨机相减。

### 4.2 8 配置 × 5 链路矩阵

`docs/validation/cache-compression-recognition-matrix-2026-11-30.md` 定义了：

| # | 读写 | cache | 压缩 |
| --- | --- | --- | --- |
| C1 | 读写 | 开 | 开 |
| C2 | 读写 | 开 | 关 |
| C3 | 读写 | 关 | 开 |
| C4 | 读写 | 关 | 关 |
| C5 | 只读 | 开 | 开 |
| C6 | 只读 | 开 | 关 |
| C7 | 只读 | 关 | 开 |
| C8 | 只读 | 关 | 关 |

本地链路 L0 不限速；L1 只限服务端→客户端；L2 只限客户端→服务端；L3 双向限速；
公网 P0 不限速。合计 40 个单元格，每格先跑 3 轮，离散度超过中位数 50% 补到 5 轮。

扩展指标固定为：每轮同时保留 `.ydcap`、服务端 pcap、watcher CSV、挂载前后镜像，
并计算 `read_overfetch`、`write_wire_amp`、`rmw_candidates`、`disk_media_share`、
`ntfs_write_targets`/`ntfs_read_targets`、`compress_ratio_*`。

### 4.3 图片预览实验

用户环境里的第二个反例：图片预览开 cache 明显更慢，而且压缩救不了。
用桌面 `图片2` 的 15 张图片（61,409,258 字节）和 Shell 缩略图 API
（`IShellItemImageFactory::GetImage`，256×256）实测：

| 场景 | 缩略图总耗时 | 系统读请求 | 系统读逻辑字节 | 32 KiB 网络块 | 网络读 frame 字节 |
| --- | ---: | ---: | ---: | ---: | ---: |
| cache=false，压缩关 | 2.98 s | 121 | 49,167,872 | 0 | 49,190,272 |
| cache=true，压缩关 | 4.06 s | 142 | 61,437,952 | 1,878 | 61,585,254 |
| cache=true，压缩开 | 5.85 s | 142 | 61,538,304 | 1,878 | 60,928,585 |

- cache 比直通慢约 36%，读字节从 49.2 MB 增加到 61.4 MB；
- 压缩只把 frame 从 61.59 MB 降到 60.93 MB（约 1.1%），耗时反而增加约 44%；
- 15 个文件的 `$DATA` 都是单个连续 run，没有碎片；direct 下的跳读来自
  Windows 缩略图 provider 的读取顺序，不是文件分散；
- cache 路径下 15 个文件都读到约 97%–100%，说明 cache 改变了系统的读取范围。

复用率：图片预览每笔 64 KiB–1 MiB 读自己就消费经过的 32 KiB 块，
块触达 1,992 次、唯一块 1,879 个，复用率只有 5.7%。cache 没有跨请求命中，
块管理变成纯开销。

### 4.4 全局 4 KiB 块的对照结果

把块改成 4 KiB、块数 ×8（总容量不变）后重测同一组图片：

| 场景 | 缩略图总耗时 | 服务端 `ReadAt` | 请求长度 |
| --- | ---: | ---: | --- |
| cache=false，32 KiB 无关 | 2.98 s | 896 | 61440 / 4096 混合 |
| cache=true，32 KiB | 4.06 s | 1,878 | 全部 32 KiB |
| cache=true，4 KiB | 16.85 s | 15,007 | 全部 4 KiB |

4 KiB 全局块消除小读放大，但把大顺序读拆成每块一次请求，慢 4.2 倍。
结论：**4 KiB 页必须和 32/64 KiB readahead 一起用，不能只改块大小。**

### 4.5 矩阵执行结果

12-01 凌晨执行完 L0–L3 与 P0，本地每个 flow 约 1 Mbps（两个 flow 共享 2 Mbps），
公网基线 `ping` 平均 66 ms、32 MiB 下载 5.3 MB/s、上传 2.76 MB/s。

`T_recognition`（ms，3 轮中位）：

| 配置 | L0 | L1 | L2 | L3 | P0 |
| --- | ---: | ---: | ---: | ---: | ---: |
| C1 读写/cache 开/压缩开 | 213 | 171 | 189 | 154 | 5292 |
| C2 读写/cache 开/压缩关 | 199 | 640 | 213 | 722 | 5225 |
| C3 读写/cache 关/压缩开 | 191 | 263 | 183 | 190 | 7600 |
| C4 读写/cache 关/压缩关 | 207 | 612 | 179 | 597 | 7448 |
| C5 只读/cache 开/压缩开 | 178 | 132 | 111 | 109 | 118 |
| C6 只读/cache 开/压缩关 | 100 | 111 | 109 | 111 | 107 |
| C7 只读/cache 关/压缩开 | 152 | 105 | 103 | 102 | 231 |
| C8 只读/cache 关/压缩关 | 114 | 104 | 100 | 141 | 346 |

结论：

1. 压缩是本地限速链路的主导因素：读 wire 从 535–564 KB 降到 33–42 KB。
2. 压缩开启时 cache 是正收益：C1 对 C3，L1 171 vs 263 ms，L3 154 vs 190 ms。
3. 压缩关闭时 cache 略慢：C2 对 C4，L3 722 vs 597 ms。
4. 只读盘在局域网内 cache 与直通接近；公网 cache 明显占优（107–118 vs 231–346 ms），
   `T_auth_to_ntfs` 从 8.2–8.3 s 降到 6.9–7.2 s。
5. 公网读写盘 cache 减少约 25%–30%，压缩在公网没有稳定收益。

这一轮也暴露了读数差异：`T_recognition` 只覆盖 `Get-Disk` 可见后的尾段，
真正的挂载 I/O 发生在 `T_disk` 之前，讨论“挂载慢不慢”要同时看 `T_auth_to_ntfs`。

---

## 5. 第三阶段：方案定稿与第一批改造（11-30）

### 5.1 旧假设为什么失效

11-30 上午的讨论把 cache 的原始假设逐条对照实际负载：

| cache 初始假设 | 实际块设备负载 |
| --- | --- |
| 时间局部性：同一块会被反复访问 | NTFS 元数据随机、低复用；图片预览一次性扫描 |
| 空间局部性：读 4 KiB 后很快读相邻 4 KiB | 系统经常按 4 KiB 跳读，或直接读 1 MiB |
| 块是读写和压缩的统一单位 | 元数据要小页，顺序数据要大窗口，图片本身不可压缩 |

三个反例同时成立：

- NTFS 识别：4 KiB 读被 32 KiB 块放大 8 倍；
- 图片预览：32 KiB 块没有复用，只增加块管理；
- 压缩：对元数据有效，对图片无效，不能作为块大小的替代答案。

### 5.2 方案 A / B / C / D

| 方案 | 内容 | 问题 |
| --- | --- | --- |
| A 全局 4 KiB 块 | 消除小读放大 | 大顺序读请求数 ×8，压缩单元变小；实测预览慢 4.2 倍 |
| B 按链路容量动态块大小 | 慢链路降低 RMW 字节 | 不区分元数据小读和顺序读，快链路仍然 32 KiB 放大 |
| C 4 KiB 页 + 自适应预读 + 范围写回 | 同时照顾元数据和顺序数据 | 改动面最大，需要重写写回层 |
| D 32 KiB 块 + 子块有效位图 | 改动比 C 小 | 块内位图、部分加载和淘汰的组合状态多，后续难维护 |

你选择方案 C，并把它压缩成“**cache 整体逻辑不变，只改三件事**”：

1. 32 KiB → 4 KiB，容量按 ×8 保持总量；
2. 连续读触发 32/64 KiB readahead；
3. `temp` 重写成 `flush`：多一个范围重叠检查，向网络层推送时合并范围；
   `pre_write` 超时后不再整块拉取覆盖写回，而是直接提交 flush。

### 5.3 收敛成最小改动

11-30 下午你在几条消息里把设计逐条固定：

- 大读（≥64 KiB）直接走 `AtIo`，不进 cache；
- 大写同样绕过 resident，直接提交 flush；
- `DiskSessionAtIo` 本来就接受任意偏移和长度，旧的块对齐是 cache 自己保证的，
  不是协议要求；
- 读写一致性由 flush 的范围覆盖和阻塞保证，不做有洞合并或 RMW 填洞；
- 传输层从 2 字节长度升到 4 字节，才能让 64 KiB 业务负载一次发出。

对应文档提交 `27cf232a`、`0c3a7b9a`、`afa2d78e`、`7b4d2f2f`、`01cdd8b7`、
`531b6ac9`、`a60ee613` 把 TODO 收窄到与当前代码的差距。

### 5.4 传输层先改：u16 → u32、单帧 64 KiB

`1e409b88`：

- 帧头从 2 字节 `u16be payload_size_m1` 改为 4 字节 `u32be payload_size_m1`；
  payload = `u32 + 1`，单帧上限 `65536 + 1024 = 66560`；
- 读侧本地长度用 `u64` 解析并在切片前校验，避免 32 位溢出；
- 业务单次 raw 上限统一为 64 KiB（Go server、network-core、compact）；
- 协议版本 5，Hello 版本 2，不兼容旧客户端；
- compact 静态表 size band 从 `61440` 归一到 `65536`，Go/Rust 表重新生成；
- 抓包分析、心跳清理、故障代理三个工具同步。

这一步让 cache 可以“把对齐后的整段交给 `DiskSession`”，由后者按 64 KiB 拆帧。

### 5.5 七项增量改造

`78d46a39`：

1. 默认块 4 KiB；FIFO/LRU/pre-write 容量按块数 ×8（`12288 / 6144 / 6144`）。
2. 连续单块读触发 readahead，默认 32 KiB，上限 64 KiB；窗口一次 `AtIo.read_at`
   拉回，请求块装 resident，其余整块在 FIFO 有空位时机会性插入。
3. large read 旁路：`length >= large_read_bypass_bytes`（64 KiB）且左侧无脏数据时
   直接 `AtIo.read_at`，不插占位、不安装、不预取。
4. large write 旁路：`length >= large_write_bypass_bytes` 且不覆盖 resident 时
   直接提交 flush，不产生块状态。
5. `temp` 换成内存 `flush` range 队列：pending/inflight、重叠阻塞、后写覆盖先写、
   发送前合并、ack 只清本批、失败退回 pending。
6. 删除 `TempBackendKind`、`temp_backend`、`temp_dir`、`temp_slots`、文件 temp 后端
   和临时目录准备。
7. `pre_write` 满整块、TTL 到期或容量压力时，直接把覆盖范围提交 flush，
   不再整块拉取覆盖写回。

验证：`cache` 79 通过、`host-media` 28 通过、`rust-cli` 59 通过、
`tauri-client cargo check` 通过。

图片预览复测（12-01 01:03 记录）：

| 场景 | 优化前 | 优化后 | 变化 |
| --- | ---: | ---: | --- |
| cache=false | 2.98 s | 2.86 s | −4% |
| cache=true，压缩关 | 4.06 s | 2.87 s | −29% |
| cache=true，压缩开 | 5.85 s | 2.90 s | −50% |
| direct，压缩开 | 未取得稳定值 | 未取得稳定值 | – |
| cache 相对 direct 的耗时 | +36% | +0.3% | 惩罚消失 |
| cache 相对 direct 的读字节 | +25% | +0.0% | 不再扩大读取范围 |

---

## 6. 第四阶段：flush 成为唯一脏数据层（12-01 上午）

### 6.1 设计讨论：单一权威来源

12-01 凌晨到早上，你围绕 `flush` 和 `pre_write` 的功能重叠连续追问：

- `flush` 在没有合并等待期时，CPU 调度不及时会退化成 4 KiB 小块，
  而数据本来是连续的；
- `flush` 应该在多次请求之间做合并，而不只是合并同一批暂存；
- `pre_write` 的 3 s TTL 和“同块局部写合并”如果 `flush` 也有，就应只保留一个；
- 按照单一来源原则，读写一致性只能有一个权威层。

最后确定：**只留一个 flush，`pre_write` 被 flush 替代，flush 有字节容量上限，
满了阻塞并立即推送最老合并块。**

### 6.2 flush 的 8 点要求

写进 `docs/tmp/archive/2026-12-01-cache-page-cache/todo-cache-page-cache.md` 第 2.2 节：

0. `resident` 固定按 4 KiB 偏移和长度对齐；`flush` 处理实际字节范围，不要求块对齐，
   也不填洞。
1. `resident` 淘汰或刷新产生的 dirty ranges 进入 `flush` pending，与已有 pending 合并。
2. 写 `resident` miss 直接进入 `flush` pending，不做整块 RMW。
3. 读 `resident` miss + flush 命中：
   - 完整覆盖：不访问远端；
   - 部分覆盖：只对缺口读远端；
   - flush 返回该块的权威视图，**不决定是否安装 resident**；
   - 前台按 touched 区间裁剪后返回。
4. 读 `resident` miss + flush miss：按 4 KiB 块对齐读远端，走 resident 的读缓存策略。
5. `flush` pending 按总字节数限制；达到上限后新的提交阻塞，同时立即派发最老范围。
6. 与 inflight 重叠的提交阻塞当前提交者；不重叠的提交继续进入 pending 并合并。
7. 远端 ack 后立即删除该范围并释放容量，本地权威性立刻失效；不引入 reader /
   dropping / droped 生命周期。并发安全靠“读在 state 锁内拷贝、ack 在同一把锁内删除”。
8. 合并语义：相邻或重叠范围合并，有洞不填；后提交覆盖先提交；
   TTL 取合并范围内最早的 `first_seen + ttl`；`Immediate` 提交的 `due_at = now`。

### 6.3 实现与删除

`4cda32cd`：

- `FlushRange` 增加 `due_at` / `first_seen` / `submit_seq`；
- `FlushPolicy::{Immediate, Hold{ttl}}`；
- `pending_bytes` 增量维护并带不变量断言；
- `take_batch(now, force, limit, batch_max)`：`due_at` 最老优先；force 忽略 TTL；
  超容量时额外选最老范围；单批软上限，超大范围不拆；
- `ack` 立即删除并释放容量，`requeue` 保留原 `due_at`；
- 写路径：`resident` miss → `SubmitFlush`；整块写 `Immediate`，局部写 `Hold{3s}`；
- 删除 `cache/src/pre_write/` 整个模块，以及 `LoadFlushForInstall`、
  `LoadFlushToResident`、`MaterializePreWrite*`、`PreWrite*`；
- 净减 515 行（+1189 / −1704）；
- 顺带修了 `read_remote_window` 失败后 `LoadingRemote` 占位块永久残留的 bug。

配置：`flush_merge_ttl=3s`、`flush_pending_limit_bytes=64 MiB`、
`flush_batch_max_bytes=4 MiB`。诊断增加 `flush_pending_limit_bytes`、
`flush_due_range_count`、`flush_oldest_pending_age_micros`。

### 6.4 三处与计划不同的取舍

| 取舍 | 内容 | 理由 |
| --- | --- | --- |
| 不增加 `flush_immediate_bytes` | `Immediate` 只由“写覆盖整块 + `large_write_bypass_bytes`”决定 | 再设一个只在这两条路径生效的阈值，等于把同一门槛表达两遍 |
| 块内多段缺口合并成一次远端读 | 读 `[first_gap, last_gap)` 到临时缓冲，再按缺口回填 | 往返恒为 1 次，多读不超过一个块；不填洞、不合成数据 |
| `pending_patches` 只在测试使用 | `enqueue_pending_patch` 加 `#[cfg(test)]` | 生产写路径对 `LoadingRemote` 块选择等待；远端读失败会撤销占位块，排队 patch 会丢写 |

### 6.5 回归结果

`cache-flush-unification-regression-2026-12-01.md`：

**写放大消失**（每格 3 轮）：

| 单元 | 写请求 | 写逻辑字节 | 写 wire |
| --- | ---: | ---: | ---: |
| L0 C2 改造前 | 20 | 126,976 | 127,716 |
| L0 C2 改造后 | 9 | 81,920 | 82,253 |
| L3 C2 改造前 | 26 | 151,552 | 152,514 |
| L3 C2 改造后 | 12 | 86,016 | 86,460 |

- 读写盘 cache 写字节下降 36%–43%，写请求数减半；
- C1 的读请求数、逻辑字节、wire 字节与改造前逐字节相同；
- 512 B 冷写用管理员直写卷对象验证：`FSCTL_LOCK_VOLUME` + `FSCTL_DISMOUNT_VOLUME`
  后在卷内偏移 12800 写 512 字节，服务端只有一笔
  `off=78336 len=512 compress=255 body=14`，没有 4 KiB 补齐或 32 KiB 放大；
- 顺序写 512 MiB：cache 191–194 MiB/s，direct 125–131 MiB/s；
- 压缩率按桶不下降：4K 读 9.12%、32–64K 读 0.53%、写 8–16K 2.92%。

文件系统层的 512 B 写仍会被 Windows/BackendRust staging 合并成 128 KiB commit，
所以端到端只能通过直写卷对象观察子块写；这不影响 cache 行为。

### 6.6 新暴露的问题：L3 压缩关慢 +225 ms

交替 A/B（奇数轮绑核、偶数轮不绑，每 batch 10 轮）压掉噪声后：

| | 中位 | 范围（10 轮） |
| --- | ---: | ---: |
| C2 cache，压缩关 | 2760 ms | 2712–4204 ms |
| C4 直通，压缩关 | 2535 ms | 2506–2661 ms |

`auth→volume` 稳定慢 225 ms（+9%）。同时排除了两个猜测：

- 不是过度读取：cache 读 827 KB 逻辑 / 561 KB body，直通 785 KB / 560 KB，
  线上 body 一样；
- 不是被 `HeavyIoGate` 卡住：两边未完成的 `ReadAt` 峰值都只有 2 个，right=4。

还确认了绑核在 L3 上没有作用：客户端平均占用 8 核的 22%、峰值 50%–63%，
服务端在 2 Mbps 下几乎空闲、steal 为 0，两边都没有 CPU 竞争可消除。
之前“绑核收紧抖动”的结论已被交替 A/B 推翻（`847aeea9`）。

---

## 7. 第五阶段：读路径整段下发（12-01 中午）

### 7.1 根因：跨块读被拆成每块一次往返

同一段 NTFS 元数据：

| | 线上读请求 |
| --- | --- |
| C2 cache | 16 × 4096（offset 1601536 起，连续 16 个块） |
| C4 直通 | 2 × 31232（offset 1603584、1634816） |

`readahead_len()` 的四条门槛是：`length <= block_size`、`touched.len() == 1`、
`offset == block_base`、`last_read_end == offset`。合起来实际只有
“4 KiB 整块 + 块对齐 + 首尾相接”的顺序读能拿到窗口；**任何跨块读恒为
`block_size`**。所以 31 KB 的 NTFS 读被拆成 8 次 4 KiB，128 KiB 读被拆成 32 次。

### 7.2 设计与拍板

你确定的规则（`docs/tmp/archive/2026-12-01-cache-read-span/todo-cache-read-span.md` 第 4 节）：

1. 只在整笔请求覆盖的块在 resident 和 flush 都缺失时走整段，不做投机读。
2. 部分命中时回退块裁决，但缺失部分从最低缺失块 `base` 到最高缺失块 `end`
   合并成一笔；中间的 flush 覆盖块照读，回来后用 overlay 盖回。
3. 安装 resident 是 best-effort，装不下只影响下次命中。
4. readahead 不动。
5. large read 旁路不动。
6. 单次整段读不设上限，帧拆分交给 `DiskSession`。
7. 入口先分区：`LoadingRemote` 回逐块等待；`Ready` 跳过；flush 覆盖跳过；
   剩下的是缺失块。
8. 失败时撤销本次插入的所有 `LoadingRemote` 占位。

### 7.3 实现与线上请求数

`4d8eaae0`：`read_locked` 在逐块路径之前先走 `read_span_touched_blocks`，
把首缺失块 `base` 到末缺失块 `end` 一次交给 `AtIo.read_at`，回来后按 4 KiB 切块
`try_insert_ready` 安装；flush 覆盖块用 overlay 盖回，其余从 span 拷给调用方。

同一段元数据的线上请求数：

| | 线上读请求 |
| --- | --- |
| 改造前 cache | 16 × 4096 |
| 改造后 cache | 32768 + 24576（2 笔） |
| 直通 | 2 × 31232 |

`cache` 95 个测试通过，新增 5 个用例：128 KiB 一笔、未对齐 31 KB 对齐成一笔、
中间 flush 覆盖块以 flush 为准、FIFO 满仍是一笔、整段失败可重试。

### 7.4 收益为什么只有 45 ms

L3（2 Mbps、无延时）各 10 轮 `auth→volume` 中位：

| 条件 | 改造前 | 改造后 |
| --- | ---: | ---: |
| 压缩关 C2 cache | 2760 ms | 2724 / 2743 ms |
| 压缩关 C4 直通 | 2535 ms | 2544 / 2551 ms |
| 差距 | +225 ms | +180 ~ +192 ms |
| 压缩开 C1 / C3 | – | 2040 / 2054 ms（持平） |

剩余差距来自预取窗口：C2 有 3 笔 4 KiB 元数据读实际取了 32 KiB，每笔 135 ms；
直通读同样 4 KiB 只要 17 ms。

更关键的是统计方法错了：2 Mbps 下 4 KiB 的**传输时延**是
`4096 × 8 / 2e6 ≈ 16.4 ms`，实测每笔 17 ms，说明虚拟网卡的传播时延接近 0。
`16 × 4 KiB ≈ 262 ms` 和 `2 × 31 KB ≈ 254 ms` 本来就该一样——字节相同，时间就相同。
这条链路是**带宽受限**模型，合并请求只减少请求数、不减少字节，换不来时间。

### 7.5 重新定义链路：L3 / L4

给 `tcctl2.sh` 加 `netem delay`（从 `/tmp/tc-delay` 读，单位 ms），重新定义：

| 型号 | 参数 | BDP（往返） | 性质 |
| --- | --- | --- | --- |
| L3 | 2 Mbps + 60 ms 单向延时 | ≈ 30 KB | 窄带高时延（弱网、卫星） |
| L4 | 200 Mbps + 60 ms 单向延时 | ≈ 3 MB | 宽带高时延（跨洲） |
| L1 | L4 参数，只限服务端→客户端 | ≈ 1.5 MB | 下载方向 |
| L2 | L4 参数，只限客户端→服务端 | ≈ 1.5 MB | 上传方向 |

结果（`auth→volume` 中位，每格 5 轮）：

| 链路 | C2 cache | C4 直通 | 倍数 |
| --- | ---: | ---: | ---: |
| L3（旧，2 Mbps 无延时） | 2743 ms | 2551 ms | 0.93× |
| L4 双向 | **5748 ms** | 9890 ms | **1.72×** |
| L4 只限服务端→客户端 | **3280 ms** | 5074 ms | 1.55× |
| L4 只限客户端→服务端 | **3280 ms** | 5126 ms | 1.56× |

L3 新参数（2 Mbps + 60 ms，10 轮中位）：cache 8062 ms，直通 12694 ms（1.57×）。
窗口内请求数 43 对 74、字节 762 KB 对 843 KB；
`n × 120 ms + bytes / 2 Mbps` 算出 8207 与 12253 ms，与实测差 2%–3%。
时间就是“请求数 × RTT + 字节 / 带宽”的直接相加。

L4 的传播与传输分离（r1）：

| 链路 | 配置 | 窗口 | 请求数 | 字节 | 传播预算 | 传输时延 | 利用率 |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| L4 双向 | cache | 5840 ms | 41 | 790 KB | 4920 ms | 31.6 ms | 0.5% |
| L4 双向 | 直通 | 9976 ms | 77 | 856 KB | 9240 ms | 34.2 ms | 0.3% |

200 Mbps 上 800 KB 只要 32 ms，链路利用率不到 1%，时间几乎全部是往返。
结论：**请求数只在链路没被打满时才是瓶颈**；L3 的数据只能比较带宽受限场景。

---

## 8. 第六阶段：预取梯子（12-01 下午）

> **现状注记（2026-12-03）**：本节记录的 `block, block, 2x, 4x, 8x` 和
> `block, 2x, 4x, 8x` 都是历史实验，已被 2026-12-02 的代码取代。当前实现是
> `block → 4×block → configured`（默认 `4 KiB → 16 KiB → 32 KiB`，配置上限
> `64 KiB`），见 `cache/src/cache/mod.rs` 的 `readahead_window` 与
> [`docs/projects/cache/orchestration.md`](../../projects/cache/orchestration.md)。

### 8.1 三版梯子

| 版本 | 提交 | 梯子 |
| --- | --- | --- |
| 第一版 | `dc538fa4` | 4K → 16K → 32K |
| 第二版 | `887889c3` | `block, block, 2x, 4x, 8x` |
| 第三版 | `0182087a` | `block, 2x, 4x, 8x`（第一次连续就预取） |

第三版的实现：`window = block << shift`，`shift = run - 1` 封顶 4，
最后 `.min(readahead_bytes)`。默认 `readahead_bytes = 32 KiB`，
代码允许配置到 64 KiB。第一次远端读只取当前块，第二次翻倍，之后逐次到上限。

预取判定在 `prepare_read_miss` 里，只在 resident 和 flush 都缺失、真要发远端读时
推进计数；命中不经过这里，所以窗口内部的读不会打断链条。

### 8.2 L3 / L4 对比

`auth→volume` 中位：

**L4（200 Mbps + 60 ms，BDP ≈ 3 MB）**

| 梯子 | cache | 直通 | 倍数 |
| --- | ---: | ---: | ---: |
| `block, 4x, configured` | **5748 ms** | 9890 | 1.72× |
| `block, 2x, 4x, 8x` | 5957 ms | 9799 | 1.64× |
| `block, block, 2x, 4x, 8x` | 6233 ms | 9605 | 1.54× |

**L3（2 Mbps + 60 ms，BDP ≈ 30 KB）**

| 梯子 | cache | 直通 | 倍数 |
| --- | ---: | ---: | ---: |
| `block, block, 2x, 4x, 8x` | 8062 ms | 12694 | 1.57× |
| `block, 2x, 4x, 8x` | 8082 ms | 12678 | 1.57× |

### 8.3 结论与未决点

- L4 上梯子越激进越好，三次结果单调（5748 / 5957 / 6233），
  200–485 ms 的跨度大于直通基线约 90 ms 的轮次抖动。
  原因：多一次预取就是一个 60–120 ms 往返，而多读的字节在 200 Mbps 下几乎免费。
- L3 上两种梯子差 20 ms（0.2%），没有区别：访问以零散 4 KiB 元数据读为主，
  爬坡很少连起来。
- 结论是预取应偏激进，`block, 4x, configured` 在 L4 最好、L3 等价。
- 当前代码仍是第三版 `block, 2x, 4x, 8x`，没有切回 `block, 4x, configured`
  （历史记录；2026-12-02 起代码已改为 `block, 4x, configured`）。
- 更长期的做法是让窗口跟随实测 RTT 与吞吐（BDP）自适应，而不是固定梯子。

---

## 9. 全链条数据汇总

| 指标 | cache 优化前 | 优化后 | 出处 |
| --- | ---: | ---: | --- |
| 识别阶段客户端→服务端写字节 | 139–152 KB | 82–86 KB | 11-25 首轮 / 12-01 flush 回归 |
| 识别阶段写请求数 | 20–26 | 9–12 | 12-01 flush 回归 |
| 图片预览 cache（L0） | 4.06 s（比直通 +36%） | 2.87 s（+0.3%） | 11-30 / 12-01 |
| 图片预览 cache + 压缩 | 5.85 s（+44%） | 2.90 s（约 +1%） | 11-30 / 12-01 |
| 图片预览读逻辑字节 | 61.4 MB（direct 49.2 MB，+25%） | 61.44 MB（direct 61.44 MB，+0%） | 12-01 |
| 顺序写 512 MiB | 125–131 MiB/s | 191–194 MiB/s | 12-01 |
| L3（2 Mbps + 60 ms）`auth→volume` | 直通 12694 ms | cache 8062 ms（1.57×） | 12-01 |
| L4（200 Mbps + 60 ms）`auth→volume` | 直通 9890 ms | cache 5748 ms（1.72×） | 12-01 |
| 公网 P0 只读识别尾段 | 直通 231–346 ms | cache 107–118 ms | 12-01 |
| 公网 P0 读写识别 | 直通 6.9–7.6 s | cache 5.2–5.3 s | 12-01 |
| 4 KiB 读压缩率（NTFS 元数据） | – | body/logical ≈ 9% | 12-01 |
| 32–64 KiB 读压缩率（元数据） | – | body/logical ≈ 0.53% | 12-01 |
| 图片 32–64 KiB 读压缩率 | – | body/logical ≈ 99% | 12-01 |

几个容易被误读的点：

1. **压缩与 cache 不是替代关系。** 慢链路上压缩把 wire 压到 2%–4%，
   但 cache 的写放大要靠 flush 解决；两者在不同层面。
2. **4 KiB 块不是单独成立的。** 没有 32/64 KiB readahead 和大 I/O 旁路，
   全局 4 KiB 会让大顺序读慢 4.2 倍。
3. **请求数只在链路未被打满时是瓶颈。** 2 Mbps 无延时下合并请求没有收益；
   2 Mbps + 60 ms 和 200 Mbps + 60 ms 下 cache 领先 1.57–1.72 倍。
4. **`T_recognition` 只覆盖尾段。** 挂载期 I/O 主要发生在 `Get-Disk` 之前，
   比较挂载开销要看 `T_auth_to_ntfs`。

---

## 10. 第七阶段：合并、审计与生命周期（12-02 → 12-06）

### 10.1 12-02：cache 分支合入 master

- `dae89d58` 把 `feature/cache-readonly-diagnostics` 合入 master；分支最后停在
  `268c360f`（演示反馈与拆除）。合入后 master 继续做 cache 收敛（`04de8a90`）。
- `1f05631c` 写了从 alpha6.2（`ed69753c`）到当时的总结，记录整个 cache 优化
  在这条线上共 140 个提交。
- `tauri-client` 不需要为新 cache 改代码：4 KiB 块、range flush、整段读、预取梯子、
  大读旁路都在 `host-media` 内部，宿主只读 `cache_busy`、`cache_enabled` 这些既有状态。
  `src-tauri` 111 个测试通过，`host-media` 28 个通过。唯一改动是删掉
  `DiskSessionAtIo.block_size_bytes`（改造后不再被读）。
- 公网演示反馈：用户手工试用后认为 cache 省掉了将近一半的文件系统识别时间，
  整体体验明显好于 alpha6.2。演示随后拆除，盘镜像恢复。
- 两条使用约束写进文档：`tauri-client` 必须用 `pnpm tauri build --no-bundle` 构建，
  否则主窗口不出现；AppKernel 控制设备单进程独占，`tauri-client` 和 `rust-cli`
  不能同时打开。

### 10.2 新旧对比：识别没有退化，预览大幅变快

基线是 `1e409b88` 的 `rust-cli-pre.exe`（旧实现：32 KiB 块、temp 文件、pre_write），
最新客户端是 4 KiB 块 + range flush + 整段读 + 大读旁路 + 预取梯子。

本地 L3（2 Mbps 双向 + 60 ms 单向，10 轮，`T_recognition` 中位 ms）：

| 配置 | 优化前 | 最新 cache |
| --- | ---: | ---: |
| C1 读写盘 cache，压缩开 | **3414** | 3802（+11%） |
| C2 读写盘 cache，压缩关 | 5910 | 6016（+1.8%） |
| C3 读写盘直通，压缩开 | 7423 | 7432（+0.1%） |
| C4 读写盘直通，压缩关 | 10376 | 10365（−0.1%） |

同一台服务端、同一镜像、每轮 `/reset`、各 5 轮的匹配对照：

| 配置 | 旧客户端 | 新客户端 | 差 |
| --- | ---: | ---: | ---: |
| C1 读写 cache，压缩开 | 3642 | 4072 | **+11.8%** |
| C2 读写 cache，压缩关 | 6232 | 6255 | +0.4% |
| C3 读写直通，压缩开 | 7933 | 7948 | +0.2% |
| C4 读写直通，压缩关 | 10847 | 11007 | +1.5% |
| C5–C8 只读 | 87 / 88 / 394 / 465 | 87 / 87 / 395 / 311 | 噪声 |

直通四格和只读四格都在 ±1.5% 以内，说明环境稳定、对照有效。C1 的 +11.8%
只出现在“读写盘 cache + 压缩开”这一格，稳定复现。

C1 差异的来源用抓包确认（同一服务端、压缩开、各 1 轮）：

| | 识别窗口 | 窗口内 `ReadAt` | 字节 | 尺寸分布 |
| --- | ---: | ---: | ---: | --- |
| 旧客户端 | 1808 ms | 12 | 393 KB | 全部 32768 |
| 新客户端 | 3811 ms | 27 | 688 KB | 4096×15，其余 16384–65536 |

新客户端多出 15 笔零散 4 KiB 读，每笔约 124 ms（一个往返加 4 KiB/2 Mbps 的传输），
按窗口算约 1.8 s，和窗口差值同量级。旧实现用 32 KiB 块，一次读顺带覆盖了邻近元数据，
后续访问命中；新实现用 4 KiB 块，这些分散的访问各自要一次往返。预取只能服务连续访问，
对零散读无效；把梯子从 `2x` 改 `4x` 只动了 0.6%，不解释这 12%。

图片预览（15 张、61,409,258 字节、cache=true、压缩关）：

| 链路 | 优化前 | 最新 cache | 倍数 |
| --- | ---: | ---: | ---: |
| 本地 L3 | 357.0 s | **283.0 s** | 1.26× |
| 公网 P0 | 126.6 / 101.9 s | **76.8 / 78.1 s** | 1.3–1.65× |

L3 的链路下限按 61.4 MB / 250 KB/s 约 245 s，新实现已经接近带宽极限；
公网 16.8 MB 那张图从 64.7/66.8 s 降到 17.0/21.1 s，原因是 64 KiB 大读旁路，
旧实现要按 32 KiB 块逐块拉。

公网识别没有可分辨差异：C1 旧 1668/1575、新 1768；C2 旧 1597/1674、新 1846，
直通两趟自己就差 ±5%–10%，差异落在链路抖动内。两代 cache 相对直通都保持约 3 倍优势。

过程中修正了一次测量装置错误：第一版 `matrix-pre` 的控制服务 `BASE` 仍指向
`matrix/`，`/reset` 和 `/compression` 实际操作的是另一对 storer，导致“两份 storer
二进制差 27%”的错误结论。修正 `BASE` 后两组回到同一水平（C2 6232 对 6255、
C4 10847 对 11007），27% 的说法作废，服务端没有版本差异。

读这组数字要先分链路模型：

| 链路 | 瓶颈 | 同一个 cache 的表现 |
| --- | --- | --- |
| 11-25 的 1 Mbps、无延时 | 字节 | 32 KiB 块放大字节，cache 反而慢 |
| 12-02 的 L3（2 Mbps + 60 ms） | 往返 | 旧 cache 比直通快 2.2 倍，新 cache 快 1.95 倍 |

同一个 cache 在两种链路模型下符号相反，所以“开 cache 让识别变慢”只对
“带宽受限 + 32 KiB 块”成立。新实现相对直通仍快 1.76–1.95 倍，C1 的 −12%
是“比旧 cache 少赚一点”，不是 cache 变成负收益。压缩开会把字节压到 3%–11%，
链路变成往返受限，C1 的多往返代价显出来；压缩关时字节多约 10 倍，更接近带宽受限，
C2 就持平。

### 10.3 收敛为干净代码（04de8a90）

`04de8a90` 是第一轮审计的代码提交，同时把 cache 改造收成可维护的实现：

- **读一致性**：跨块整段读和预读附带块在远端读返回后复查 `mutation_epoch`，
  读取期间发生本地写或写回完成时不再安装旧数据；写等待容量后重新检查 resident。
- **flush 数据结构**：`FlushRange` 改为按段持有数据，无覆盖追加只移动或切分引用，
  裁剪片段用 `compact_slice` 紧凑复制；失败范围按 `retry_at` 做 10 ms 到 1 s 的
  指数退避；后台脏块扫描遵守 `flush_pending_limit_bytes`，容量不足时停止并由
  scheduler 派发。
- **删除遗留**：`pending_patches` 只有测试在推进，删除；`temp` 模块的
  `backend.rs`、`file.rs`、`memory.rs`、`mod.rs` 全部删除。
- **新增测试**：`tests/consistency.rs` 309 行，`tests/flush.rs` 补 142 行，
  `test_support/scheduler_probe.rs` 81 行。
- **仓库规则**：`.gitignore` 改为子项目各自维护，根目录只保留根级产物。

同一轮还修了驱动、host-media、rust-cli、服务端和工具的问题，记录在
`docs/progress/2026-12-03/第一轮审计.md`。验证：`cache` 111、`host-media` 31、
`rust-cli` 69、`network-core` 144、`BackendRust` 36。

### 10.4 12-03：五轮审计

12-03 一天内做了五轮全项目审计，主题从“原则与职责”转到“生命周期、并发与关闭”：

| 轮次 | 提交 | 主要范围 |
| --- | --- | --- |
| 第一轮 | `04de8a90` | cache 读一致性、SCSI DIRECT ACK/reset、介质地址、host-media 映射、工具与文档 |
| 第二轮 | `d27ffcd6` | KMDF 同步命令的 IO_STATUS、SCSI 拆除分层、AppKernel 取消与 join、服务端暂停队列、host 读锁、compact 流式解码；删除 `WRITE_ACK_BATCH` 与 chunked-flate |
| 第三轮 | `6f139f17` | 文档与实现不一致；随后 `2c7822f1` 撤销 ack 指针的 `ProbeFor*` 校验 |
| 第四轮 | `ae0281c6` | 镜像、VPD、状态码、关闭路径等条目 |
| 第五轮 | 文档与复核 | 只记录与复核，不直接改代码；关闭/暂停条目映射到 12-04 的 TODO |

cache 相关的几条：

- 第二轮删除了独立的 `WRITE_ACK_BATCH`：AppKernel ack 线程、状态字段、
  KMDF/SCSI 命令分支全部移除，命令号 23 保留为空号；写 ack 只随 `WRITE_BATCH` 携带。
- 第二轮把 `flush_io_parallelism` 默认值改为 4，`HeavyIoGate` 的 right 上限取同一配置，
  两处不再各自维护。
- 第三轮的 `2c7822f1` 修的是上一轮引入的校验错误：`ProbeForRead/Write` 用在
  KMDF proxy 路径的 `KernelVa`/`SourceVa`/`MediaVa` 上，这些是内核地址，Probe 会把
  所有 ack 判失败，VM 回归发现后撤销。
- 第五轮复核索引（`docs/validation/审计复核索引.md`）撤回了多条不成立的审计条目：
  VPD page 0 的 `sizeof` 结论、`0x1202` 状态码表、VDI start marker 半写、
  NTFS `HiddenSectors` 截断等。原因集中在“没有先查结构体定义、协议是否穷尽、
  崩溃模型是否覆盖”，工作流因此补了“上游追溯”规则。

关闭路径在同一时期改成 fail-fast：`83c9ab0a` 把 KMDF 的 abandon 路径换成
debug 构建的确定性失败（超预算记录后 `DebugBreak`，release 无限等待），
`ab447cdc` 加 debug-only 关闭故障注入；`close-invariants.md` 写了 I1–I9 不变式。
审计索引里“abandon 删除后 release 无超时”被记为设计取舍，不再按缺陷上报。

文档和仓库也在这轮整理：`cache-optimization-journey` 从 `docs/tmp` 移到
`docs/progress/2026-12-01/`，已完成的 TODO 归档，cache 默认值表只保留在
`cache-SDK文档.md`，`runtime-constraints.md` 改为引用。

### 10.5 12-04：关闭与暂停生命周期

`docs/tmp/2026-12-04-close-pause-lifecycle.md` 的目标是一句话：

> 从驱动到介质的每一层只回答一个问题：我返回时，我拥有的资源是否已经确定不会再被使用？
> 不能确定就不返回。

按层实现：

- **SCSI**：建盘、删盘、系统移除和关闭清扫共用 per-target 生命周期栅栏；
  `REMOVE_ALL` 一次取全部栅栏，任一失败就反向释放并返回 BUSY，不做部分成功。
- **KMDF**：关闭 owner 对 `STATUS_DEVICE_BUSY` 在预算内重试；debug 预算用完记录故障
  快照并 bugcheck，release 无限重试。`Closing` 置位后只放行生命周期命令和幂等的
  `RemoveAllDisks`，迟到的 `CreateDisk` 不能重新认领会话。
- **AppKernel**：`AkRemoveDisk` 置 `Removing`、发 worker 停止信号、重试 `REMOVE_DISK`
  到确定结果，再停 worker、发 `DiskRemoved`、释放 `AK_DISK`、统一返回成功；
  驱动侧错误只进事件。删除 `Abandoned`、`AkDiskIsAbandoned`、`AkDiskTeardown` 的
  失败返回；`AkClose` 改成 all-or-nothing，要么全部盘回收后返回，要么不返回。
- **BackendRust**：只保留一个拆除 owner；`removing` 标记在 runtime 锁内置位，
  `stage_write`/`write_target` 拒绝新写；选 target、存在检查、插表在同一把 map 锁内
  完成；`AkRemoveDisk` 返回后无条件清 handle、释放 media、摘除 runtime。
- **数据处置**：安全删除（资源管理器弹出、托盘“安全删除硬件”）走
  `StopPending` / `AdoptStagingAck` 后进入 `Syncing`；应用“拔出”、删除磁盘、
  失效清理和确认后的退出一律 Discard。退出确认同时统计 `has_unflushed_writes`
  和 `Syncing`。
- **暂停**：读循环按帧读入顺序产生 `Frame.AdmittedBeforePause`，`BeginIO` 只拒绝
  暂停后到达的请求；删除 `WaitSessionIdle`、`PauseDrainTimeout` 和 pause 的
  `0x1205` 含义，`0x1205` 只保留 `CompactRenegotiate`。
- **cache 默认值**：`dirty_scan_interval` 改为 100 ms，默认值表只保留一份。

提交：`32adc277`（driver）、`5505f72f`（host）、`ec0abb70`（server）、
`d96f680c`（docs）。验证：`server go test ./...`、`BackendRust` 48、
`rust-cli` 70、`tauri-client` 111、`host-media` 36、`network-core` 148、
`yddr` 88+1+1、`cache` 111；`AppKernel` Debug/Release 构建通过，
`YumeDiskSCSI`/`YumeDiskKMDF` 源码编译通过（`inf2cat` 因本地日期超前报错，未签目录）。

### 10.6 12-05：评审判定的落实

`f572e8cc` 按四份设计评审的结论改：

- **gateway**：新增 `enqueueBarrier`，从读循环准入到 gateway→storer writer 入队计数；
  `SessionPause` 等计数归零后以 normal 帧发出，排在预暂停 data 之后；超时返回
  `0x1201` 并复位客户端 writer gate。暂停 session 的 normal 队列满从 fail-fast
  改为阻塞，上限保持 1024。
- **storer**：`CompactRenegotiate` 安装新版本前等待 `dataPending` 归零（请求解码 +
  响应入队），不设超时，用客户端 5 秒控制预算兜底。删除 writer 的
  `urgentBurstLimit`/`urgentSinceNormal`，urgent 永远优先。
- **宿主拆除**：`wait_for_media_instance`、`wait_for_direct_write_targets` 改为无期限
  等待；拆除期间保持 `removing`，release 完成后才复位。删除结果改成
  `Result<Option<Box<dyn Media>>, RemoveError>` 三态，`Ok(None)` 表示已不存在、
  已移除或介质已被接管。
- **host-media**：接管 staging 从 `write_locked`（会进 cache）改为
  `write_adopted_direct`（直写远端）；`SyncGate` 串行化 cache flush 和 staging
  直写，先 flush cache，再按队列顺序直写 staging；`drain_for_release(Adopt)`
  失败时保留队列和 pending，runtime 保持 `Syncing`。
- **诊断**：AppKernel 增加 `AkQueryDiskWaitState`，覆盖 Remove 重试、两次 join、
  回调排空、会话 sweep、单盘 teardown；YDDR 增加 `register_budget_probe`，
  `yddr-product` 注册 `appkernel-disk-wait`（5 秒），超预算打开 incident/snapshot。
- **C5**：客户端 `TLS_HANDSHAKE_TIMEOUT` 和 `HELLO_IO_TIMEOUT` 合并为
  `BOOTSTRAP_TIMEOUT = 5s`，TCP 连接之后、TLS 和 Hello 共用绝对 deadline。

这一轮没有做：VM 故障注入（并发建删盘、REMOVE_DISK 超时、worker 停不下来、
写回调停机、KMDF 清扫 BUSY）、Driver Verifier、200 轮长稳、慢链路上的 pause
屏障和 renegotiate 等待、YDDR budget probe 的真实卡死现场验证。

### 10.7 12-05/06：等待可结束性（进行中）

12-05/06 的话头从“关闭路径”扩到“所有阻塞等待是否都能结束”。四份只读审计按组件分区：

| 分区 | 条目 | A 上游干净 | B 上游缺陷 | C 外部依赖 | D no-return | 等待环 |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| 驱动栈（AppKernel/KMDF/SCSI） | 52 | 33 | 6（去重后 5 个根因） | 9 | 4 | 9 条，4 条仍存在或条件成立 |
| 宿主（rust-cli/tauri） | 40 | 8 | 13 | 14 | 5 | 2 条 |
| 服务端 | 37 | 25 | 5 | 4 | 3 | 1 条（有 5 秒预算出口） |
| YDDR | 15 | 12 | 0 | 2 | 1 | 0 条 |

“等待可结束”的定义：上游在有限步内必然把下游等待的条件推进为真，不依赖下游先归还下游
正在等的东西，也不依赖外部再做一个动作。可结束后只允许两类等待：debug 构建有
fail-fast 预算并能看到卡在哪一阶段；release 无界，但由上游干净性保证必然返回。

几个当前结论：

- 驱动栈的 5 个根因集中在“旧 owner 没人收”：`RemoveAllDisks` 与 `CreateDisk`
  的 owner 归属、SCSI 媒体 worker 缺页与线程 join、KMDF `SessionLock` 持锁跨同步
  detach、AppKernel 心跳 join 与同步 IOCTL 取消、`REMOVE_DISK` 重试与 watchdog close。
- 宿主的两条等待环：tauri 退出线程的 `shutdown_network` 抢 `network_client` 锁，
  与 `update_disk` 持锁等 `wait_for_binding` 互等；rust-cli 的 `nc` 命令持 `CliHost`
  锁等待重连绑定，与 reaper 线程互等。
- 服务端还剩一条内部环：gateway 的 pause enqueue barrier 与 session close barrier
  互等，有 5 秒控制预算作为出口；`f572e8cc` 删除 urgent 让步后，历史的两条环已闭合。
- YDDR 没有等待环，唯一无界链是 `SessionStore::drop` → `SnapshotWorker::shutdown`
  → `join()`，这条是第二轮审计 `d27ffcd6` 引入的。

12-06 的几份 TODO（`2026-12-06-wait-convergence-*.md`、`2026-12-06-akdisk-handle-refactor.md`、
`2026-12-06-aksession-handle-refactor.md`）还没有提交。AppKernel 的 `session/*`、
`disk/*` 和 `common/internal.h` 正被另一个代理改成句柄/引用计数，工作区处于中间状态；
接手前要按 `include/appkernel.h` 和 SDK 文档重新核对。

### 10.8 当前判断

- cache 这条线在 12-02 已经合入 master，随后完成收敛、五轮审计和 diagnostics 覆盖。
  剩下的 cache 专属问题只有 C1 的 +11.8%，只出现在“读写盘 cache + 压缩开”这一格，
  原因是 4 KiB 块把零散元数据读变成更多往返。三种处理方式已经写在
  `cache-ab-matched-pairs-2026-12-02.md`：保持现状、冷 miss 一律拉 32 KiB 窗口、
  按链路 BDP 自适应。
- 项目主线已经从 cache 转到关闭/暂停生命周期和全栈等待可结束性；cache 不再是活跃开发线。
- 12-05/06 的工作区有很多未提交修改和未跟踪 TODO，当前 HEAD `f572e8cc` 领先
  `origin/master` 9 个提交，不能把工作区当作已完成状态。

---

## 11. 提交与分支状态

- 整体起点是 alpha6.2 的 `ed69753c`（`chore(release): bump the product to alpha6.2 and components to 0.1.2.1`）；12-02 的总结记录从该提交到 `feature/cache-readonly-diagnostics` 共 140 个提交。
- 12-02 `dae89d58` 把 `feature/cache-readonly-diagnostics` 合入 master；分支最后停在 `268c360f`。
- 合入后 master 继续做 cache 收敛（`04de8a90`）、五轮审计和关闭/暂停生命周期；当前 HEAD 是 `f572e8cc`，领先 `origin/master` 9 个提交。
- 12-05/06 的等待可结束性和 AppKernel 句柄重构尚未提交，工作区有大量已修改文件和未跟踪文件。
- GitHub 远端未推送，只有 `origin`（Gitea）同步。

以下 23 个 cache 提交已经全部合入 master（`dae89d58`）：

```text
b133ab2e docs: compare three readahead ladders on L3 and L4
0182087a cache: start prefetching at the first contiguous read
f11b99e6 docs: redefine L3 as 2 Mbps with 60 ms delay and measure the new ladder
d4215a34 docs: compare readahead ladders on the delay link
887889c3 cache: slow the readahead ladder to block, block, 2x, 4x, 8x
2fc19b17 docs: measure the read span on a delay-dominated link
dc538fa4 cache: ramp readahead 4K -> 16K -> 32K and record the link-model finding
ccb103f9 docs: record the span-read outcome
4d8eaae0 cache: read the missing span with one aligned request
32bbef2c docs: plan the block-aligned whole-span read path
5b4b0e53 docs: rule out the HeavyIoGate cap as the L3 comp-off regression cause
e426c7ba docs: interleaved L3 A/B with CPU accounting
847aeea9 docs: correct the L3 CPU pinning conclusion
f04b65eb docs: verify 512 B cold write via raw volume and re-run L3 with CPU pinning
652e44b0 docs: record flush unification regression results
4cda32cd cache: unify flush as the only dirty layer and drop pre_write
1131d526 docs: fill cache flush TODO workflow and development principles
f11fbbb9 docs: clarify flush read ownership in cache TODO
4eacd9f9 docs: plan flush-only cache with TTL, capacity and immediate ack
4e542a68 docs: measure compression ratio by request range size
c4ace253 docs: re-measure image preview with the new cache
83f566f8 docs: record cache/compression recognition matrix results
78d46a39 feat(cache): replace temp with range flush and add 4 KiB block tuning
```

上游铺垫（已在 master）：

```text
1e409b88 feat: switch transport framing to u32 length and raise raw limit to 64 KiB
ad080beb feat: add cache IO capture and read-only cache test path
fd825266 docs: define network directions and cache capture plan
c707aa67 docs(tmp): restore the slow-link cache todo
d6d249ad fix(tauri-client): separate cache dirt from staged writes
500ef790 docs(tmp): record the slow-link cache penalty and the stuck busy badge
c12b448a refactor(cache): deduplicate the temp block indices and share the materialize path
7200051d refactor(host-media): flush once and split the network media component
```

---

## 12. 当前状态与未完成事项

1. **C1 在 L3 上慢 11.8%。** 只出现在“读写盘 cache + 压缩开”这一格。抓包显示新实现
   在识别窗口内多出 15 笔零散 4 KiB 读，每笔约 124 ms。三种处理方式：保持现状、
   冷 miss 一律拉 32 KiB 窗口、按链路 BDP 自适应；尚未选定。
2. **自适应预取未实现。** 当前固定梯子 `block → 4×block → configured`，默认 32 KiB，
   可配到 64 KiB；还没有按实测 RTT/吞吐选窗口。
3. **只读盘预览（C5–C8）未测。** ro 镜像共享只读，铺图需要离线改盘。
4. **cache 100 ms 脏块扫描的 VM 回归未做。** 12-04 把 `dirty_scan_interval` 改为
   100 ms，单元测试通过，还没在 VM 上看长稳。
5. **关闭/暂停的 VM 验证未做。** 并发建删盘、`REMOVE_DISK` 超时、worker 停不下来、
   写回调停机、KMDF 清扫 BUSY、Driver Verifier、200 轮长稳、慢链路 pause 屏障与
   renegotiate、YDDR budget probe 的真实卡死现场。
6. **等待可结束性的 B 类缺陷未修。** 驱动栈 5 个根因、宿主 13 条、服务端 5 条；
   四份 12-06 TODO 还没有提交。
7. **AppKernel 句柄/引用计数重构在另一个代理手里。** `session/*`、`disk/*` 和
   `common/internal.h` 是未提交的中间状态；接手前要按 `include/appkernel.h` 和
   SDK 文档重新核对。
8. **cache 瞬时 CPU 压力仍是保留意见。** 归档在
   `docs/tmp/archive/2026-11-14-cache-cpu-pressure/`，代码无改动。
9. **VDI journal 恢复暂缓。** 归档在
   `docs/tmp/archive/2026-12-04-vdi-journal-recovery/`。

---

## 13. 附录

### 13.1 关键提交索引

| 日期 | 提交 | 内容 |
| --- | --- | --- |
| 11-18 | `500ef790` | 记录慢链路 cache 代价与“缓存中”卡住分析 |
| 11-20 | `c707aa67` | 恢复慢链路 TODO |
| 11-22 | `d6d249ad` | 拆分 cache 脏数据与 staging 积压 |
| 11-25 | `fd825266` | 方向术语与抓包计划 |
| 11-26 | `ad080beb` | 磁盘抓包、`rocache`、分析工具 |
| 11-30 | `27cf232a` | 传输层与 cache 改造 TODO |
| 11-30 | `1e409b88` | 4 字节帧、64 KiB raw 上限、协议 v5 |
| 11-30 | `78d46a39` | 4 KiB 块、readahead、大 I/O 旁路、temp→flush |
| 12-01 | `4cda32cd` | flush 取代 pre_write，成为唯一脏数据层 |
| 12-01 | `4d8eaae0` | 读缺失跨度按块对齐一次下发 |
| 12-01 | `dc538fa4` | 预取 4K→16K→32K |
| 12-01 | `887889c3` | 预取改成 block, block, 2x, 4x, 8x |
| 12-01 | `0182087a` | 第一次连续就读开始预取 |
| 12-01 | `b133ab2e` | 三种梯子在 L3/L4 上的对比记录 |
| 12-02 | `3556953f` | 第一次连续读直接跳到 4× 窗口（当前梯子 `block → 4×block → configured`） |
| 12-02 | `dae89d58` | cache 分支合入 master |
| 12-02 | `04de8a90` | 第一轮审计；cache 收敛为干净实现 |
| 12-02 | `1f05631c` | alpha6.2 到当前的 cache 工作总结 |
| 12-03 | `d27ffcd6` | 第二轮审计（驱动、host、server、cache 配置） |
| 12-03 | `6f139f17` | 第三轮审计（文档与实现对齐） |
| 12-03 | `2c7822f1` | 撤销 ack 指针的用户地址 Probe |
| 12-03 | `83c9ab0a` / `ab447cdc` | 关闭 fail-fast 与 debug 故障注入 |
| 12-03 | `ae0281c6` | 第四轮审计修复 |
| 12-04 | `32adc277` / `5505f72f` / `ec0abb70` / `d96f680c` | 关闭/暂停生命周期的驱动、宿主、服务端与文档 |
| 12-05 | `f572e8cc` | 评审判定落实（暂停屏障、三态拆除、预算探针） |

12-02 的 A/B 复测还覆盖了以下未列入上表的服务端与介质栈提交：`cc0fd594` / `1566b4a7` / `e30b84d5`（文件盘映射段投递、大段读走 passive worker、媒体段统一到 copy worker）、`fd6d7581`（媒体栈去掉 SharedMemory）、`658f40b5`（回写错误向上传播，adopt 移出磁盘锁）、`c4690d0e` / `2b9e8d55` / `56082266`（服务端状态包、连接索引、`-c` 配置收敛）。复测数据见 [本地 L3 对比](../../validation/cache-l3-vs-preoptimization-2026-12-02.md) 与 [公网对比](../../validation/cache-public-vs-preoptimization-2026-12-02.md)。

### 13.2 相关文档索引

| 文档 | 内容 |
| --- | --- |
| `docs/validation/cache-slow-link-direction-2026-11-25.md` | 首轮方向定位、NTFS 写归属、只读盘与压缩对照 |
| `docs/validation/cache-compression-recognition-matrix-2026-11-30.md` | 8 配置 × 5 链路矩阵定义与结果 |
| `docs/validation/image-preview-read-pattern-2026-11-30.md` | 图片预览读模式、32 KiB 与 4 KiB 对照、优化后复测 |
| `docs/validation/cache-flush-unification-regression-2026-12-01.md` | flush 统一回归、512 B 冷写、L3 交替 A/B |
| `docs/validation/cache-read-span-and-link-model-2026-12-01.md` | 整段读、传播/传输分离、L3/L4 定义、预取梯子 |
| `docs/validation/cache-compression-ratio-by-range-2026-12-01.md` | 按范围大小的压缩率 |
| `docs/validation/cache-l3-vs-preoptimization-2026-12-02.md` | L3 新旧对比与预取梯子复测 |
| `docs/validation/cache-public-vs-preoptimization-2026-12-02.md` | 公网新旧对比 |
| `docs/validation/cache-ab-matched-pairs-2026-12-02.md` | 同服务端匹配对照、C1 窗口请求数 |
| `docs/validation/审计复核索引.md` | 五轮审计的撤回与复核 |
| `docs/protocols/driver-app/close-invariants.md` | 关闭路径 I1–I9 不变式 |
| `docs/tmp/2026-12-04-close-pause-lifecycle.md` | 关闭/暂停 TODO 与实施现状 |
| `docs/tmp/2026-12-06-wait-convergence-*.md` | 四个分区的等待可结束性审计（进行中） |
| `docs/tmp/archive/2026-12-01-cache-page-cache/todo-cache-page-cache.md` | flush 8 点要求与实现记录（已完成并删除） |
| `docs/tmp/archive/2026-12-01-cache-read-span/todo-cache-read-span.md` | 整段读的规则与实现（已完成并删除） |
| `docs/tmp/todo-network-cache-slow-link.md` | 慢链路 TODO 的原始假设与首轮结果（已删除） |
| `docs/tmp/archive/2026-11-30-transport-frame-u32/todo-transport-frame-u32.md` | 4 字节帧改造（已完成并删除） |
| `docs/projects/cache/` | cache 组件、flush、resident、orchestration、perf 等现行文档 |

### 13.3 测试数量变化

| 时间 | `cache` | `host-media` | `rust-cli` | 其它 |
| --- | ---: | ---: | ---: | --- |
| 11-30 第一批改造 | 79 | 28 | 59 | `tauri-client cargo check` 通过 |
| 12-01 flush 统一 | 90 | 28 | 59 | `yddr` 工作区全部通过 |
| 12-01 整段读 | 95 | – | – | 新增 5 个整段读用例 |
| 12-01 预取梯子 | 96 | – | – | 新增 2 个预取爬坡用例 |
| 12-02 收敛 | 111 | 31 | 69 | network-core 144、BackendRust 36 |
| 12-05 评审落实 | 111 | 36 | 70 | server 全绿、tauri 111、network-core 148、BackendRust 48、yddr 88+1+1 |

---

本文到这里结束。2026-12-02 之后的合并、新旧对比、五轮审计和关闭/暂停生命周期
见第 10 节；12-05/06 的等待可结束性仍在进行中，完成后应追加到
`docs/progress/2026-12-05.md` 或新建日期页，本文只保留到 2026-12-06 这条时间线。
