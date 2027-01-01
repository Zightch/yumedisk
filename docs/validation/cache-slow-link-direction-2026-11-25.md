# 慢链路下 cache 挂载方向分析（2026-11-25）

> 历史验证记录：本文记录当时构建的测量结果与结论，正文中的 `Media::read_locked` / `write_locked`、`DiskSessionAtIo`、`AtIo` 等是当时接口或内部名称；当前公共接口为 `ByteIo` 的 `read_at`、`write_at`、`fill_range`、`flush`（见 [ByteIO SDK 与绑定](../public/byteio-sdk.md)），本文正文保持当时记录，未按新名称回写或重新测量。


## 1. 目的

回答“cache 拖慢网络盘读写”的根因方向问题：慢的是 **服务端→客户端** 的读路径，
还是 **客户端→服务端** 的写路径。本轮只做测量和初步定位，不修改 `cache` 代码。

## 2. 环境

| 项 | 值 |
| --- | --- |
| 客户端 | `vm_win11`，`rust-cli` SHA-256 `6454f96f…555426f4`（含 `rocache` 开关） |
| 客户端驱动 | 当前 `master` 源码重新构建的 `YumeDiskSCSI.sys` / `YumeDiskKMDF.sys` |
| 服务端 | `vm_debian`，`storer` whole 模式 |
| 服务端介质 | tmpfs 挂载目录下的 `analysis.img`，2 GiB MBR + NTFS，无物理磁盘 I/O |
| 协议 | `zydn://192.168.86.133:9736` 明文，默认压缩关；压缩对照见第 9 节 |
| cache | 默认参数，`block_size_bytes=32768` |
| 限速 | `ens36` egress + ingress/ifb0，各 1 Mbit/s，`tbf burst 32kbit latency 400ms` |
| 镜像 | 干净镜像与 `fsutil dirty set` 后的脏镜像各一份；读写场景每轮恢复同一份 |
| 轮次 | 每个场景 3–8 轮，表内注明 |

服务端用 tmpfs 文件后端而不是 `ram_size`，原因是需要在每轮之间恢复同一份 NTFS
镜像；tmpfs 不产生物理磁盘 I/O，结论里不叠加服务端存储延迟。早期矩阵用
`/dev/shm`，压缩对照改到独立 tmpfs 挂载，避免 `/dev/shm` 被外部清理。

## 3. 抓包与对齐

客户端在 `auth` 前启动 `debug capture`，记录 `Media::read_locked` / `write_locked`
的系统读写请求；服务端同时用 `tcpdump -i ens36 'tcp port 9736'` 抓包。两边都记录
墙钟时间，离线用 `tools/analyze_yumedisk_io.py` 解析：

```bash
python -I tools/analyze_yumedisk_io.py --disk-cap tmp/client.ydcap
python -I tools/analyze_yumedisk_io.py --pcap tmp/server.pcap
```

磁盘抓包和 pcap 的请求数能够对齐：磁盘侧一次 64 KiB / 128 KiB 读会被
`raw_limit_bytes=61440` 拆成多次 `ReadAt`，拆片后 pcap 的 `ReadAt` 数量与磁盘侧
逻辑读一致。

## 4. 时间指标

Windows 侧每 100 ms 轮询一次，记录三个时刻：

- `disk`：`Get-Disk` 出现 2 GiB `YumeDisk`
- `partition`：分区出现盘符
- `volume`：`Get-Volume` 报出 NTFS

`vol` 是从轮询开始到 NTFS 可见的总时间；`vol-disk` 是磁盘出现后到 NTFS 可见的时间，
也就是 NTFS 识别阶段。三个时刻同时和磁盘抓包第一条请求的墙钟时间对齐。

## 5. 结果

3 轮中位数：

| 场景 | cache=false `vol` | cache=true `vol` | cache 差值 | cache=false `vol-disk` | cache=true `vol-disk` |
| --- | ---: | ---: | ---: | ---: | ---: |
| 仅限制 服务端→客户端 1 Mbps，干净 NTFS | 11.03 s | 9.65 s | **−1.38 s（−12.5%）** | 5.21 s | 4.44 s |
| 仅限制 客户端→服务端 1 Mbps，干净 NTFS | 7.11 s | 9.13 s | **+2.02 s（+28.4%）** | 1.14 s | 3.66 s |
| 双向 1 Mbps，干净 NTFS | 11.73 s | 13.26 s | **+1.53 s（+13.0%）** | 5.83 s | 7.94 s |
| 双向 1 Mbps，脏 NTFS | 10.03 s | 11.15 s | **+1.12 s（+11.2%）** | 4.88 s | 5.92 s |

链路请求字节（3 轮中位数，只统计 `ReadAt` / `WriteAt`）：

| 场景 | cache | 客户端→服务端 写逻辑字节 | 客户端→服务端 写 frame 字节 | 服务端→客户端 读 frame 字节 | 32 KiB 整倍数写请求 |
| --- | --- | ---: | ---: | ---: | ---: |
| 仅限制 服务端→客户端 | false | 139,264 | 140,337 | 636,232 | 0 |
| 仅限制 服务端→客户端 | true | 688,128 | 688,905 | 557,845 | 21 |
| 仅限制 客户端→服务端 | false | 139,264 | 140,337 | 636,232 | 0 |
| 仅限制 客户端→服务端 | true | 622,592 | 623,295 | 557,845 | 19 |
| 双向 | false | 139,264 | 140,337 | 636,232 | 0 |
| 双向 | true | 688,128 | 688,905 | 557,845 | 21 |
| 双向 + 脏 NTFS | false | 65,536 | 66,091 | 566,019 | 0 |
| 双向 + 脏 NTFS | true | 327,680 | 328,050 | 590,534 | 10 |

磁盘抓包（客户端侧）3 轮中位数：

| 场景 | cache | 读请求 | cache 读 p50 | cache 写 p50 | 读逻辑字节 | 写逻辑字节 |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| 仅限制 服务端→客户端 | false | 86 | 33.9 ms | 1.2 ms | 891,904 | 139,264 |
| 仅限制 服务端→客户端 | true | 86 | 0.007 ms | 0.009 ms | 891,904 | 139,264 |
| 仅限制 客户端→服务端 | false | 86 | 0.97 ms | 34.5 ms | 891,904 | 143,360 |
| 仅限制 客户端→服务端 | true | 86 | 0.006 ms | 0.010 ms | 891,904 | 139,264 |
| 双向 | false | 86 | 33.9 ms | 34.1 ms | 891,904 | 139,264 |
| 双向 | true | 86 | 0.007 ms | 0.009 ms | 891,904 | 139,264 |
| 双向 + 脏 NTFS | false | 63 | 32.3 ms | 24.1 ms | 797,696 | 65,536 |
| 双向 + 脏 NTFS | true | 63 | 0.009 ms | 0.010 ms | 797,696 | 65,536 |

## 6. 结论

1. **问题方向是客户端→服务端写路径，不是服务端→客户端读路径。**
   开 cache 后，系统侧读写请求的数量和逻辑字节几乎不变，但客户端→服务端
   `WriteAt` 从约 139 KB 放大到约 688 KB（4.5–5 倍），写请求全部落在 32 KiB
   整倍数上。这就是 cache 块物化和回写造成的写放大。
2. **只限制服务端→客户端时，cache 仍然更快。**
   同一场景下 cache 把 94 次小 `ReadAt` 合并成 31 次 32 KiB `ReadAt`，
   服务端→客户端字节从约 636 KB 降到约 558 KB；多出来的客户端→服务端写字节
   不受限速影响。因此不能把可写盘的 cache 慢归因到读块获取。只读盘强制 cache
   时的读过度获取见 8.2 节，两者不矛盾：可写盘的读合并减少了字节，只读强制
   cache 在分散元数据上反而多取了相邻块。
3. **只限制客户端→服务端时，cache 由快变慢。**
   `vol-disk` 从 1.14 s 增加到 3.66 s，正好对应约 480 KB 额外写字节在 1 Mbit/s
   链路上的传输时间。双向限速下同样增加，但被读方向的收益部分抵消。
4. **额外时间发生在 NTFS 识别阶段，不是磁盘枚举阶段。**
   磁盘出现时间距第一条介质请求约 0.3–0.6 s，各场景差异不大；cache 的差值主要
   落在 `vol-disk`。
5. **cache 的 `Media::read_locked` / `write_locked` 本身几乎不耗时。**
   cache=true 时读 p50 约 6–10 µs、写 p50 约 8–10 µs，说明系统侧看到的是本地
   缓存命中和暂存；真正等待发生在 cache worker 的块加载、RMW 物化和回写，磁盘
   抓包里看不到，只能在 pcap 和整体时间里看到。
6. **脏 NTFS 不改变方向。**
   脏镜像下 cache 仍然把客户端→服务端写字节放大 5 倍，仍然更慢；只是系统侧
   绝对请求数比干净镜像少。
7. 本轮环境里双向限速的 cache 代价是 11%–13%，不是旧记录里的约 3 倍。旧数据
   只能说明“cache 可能显著变慢”，不能当作固定倍率；倍率取决于链路方向、cache
   参数和服务端介质。

## 7. 识别阶段写入的 NTFS 结构

用同一份 2 GiB MBR + NTFS 镜像解析写入偏移，工具为
`tools/analyze_ntfs_writes.py`。分析基线是按同一 diskpart 参数重新格式化的
2 GiB MBR + NTFS 镜像；`$MFT` 起始 `0x2aab5000`、`$LogFile` 起始
`0x2a494000` 与抓包里的写偏移一致，说明 MFT/日志布局可对齐。干净镜像第一次
识别时，客户端共发出 29 笔写、139,264 字节，全部是 NTFS 元数据，没有用户数据：

| 目标 | 写次数 | 字节 | 占比 | 内容 |
| --- | ---: | ---: | ---: | --- |
| `$LogFile:$DATA` | 17 | 73,728 | 52.9% | `RSTR` 重启页 4 笔，`RCRD` 记录页 13 笔 |
| `$MFT:$DATA` | 3 | 28,672 | 20.6% | 记录 0–11、24–35、36–39 |
| `$Secure:$DATA` + `$INDEX_ALLOCATION` | 3 | 12,288 | 8.8% | 安全描述符流和索引 |
| `$Bitmap:$DATA` + `$MFT:$BITMAP` | 3 | 12,288 | 8.8% | 簇分配位图和 MFT 记录位图 |
| `$MFTMirr:$DATA` | 1 | 4,096 | 2.9% | 前 4 个 MFT 记录镜像 |
| `$AttrDef:$DATA` | 1 | 4,096 | 2.9% | 属性定义表 |
| `.:$INDEX_ALLOCATION` | 1 | 4,096 | 2.9% | 根目录索引块 |

具体内容：

- `$LogFile` 的 `RCRD` 页携带 LSN `0x13000`、`0x15000`、`0x16000`、
  `0x2027af`、`0x202bae` 等，是上面这些 MFT / 索引 / 位图修改的 redo/undo
  事务记录；`RSTR` 页是日志重启页。它们不包含用户文件内容。
- MFT 记录 0–11 覆盖 `$MFT`、`$MFTMirr`、`$LogFile`、`$Volume`、`$AttrDef`、
  根目录 `.`、`$Bitmap`、`$Boot`、`$BadClus`、`$Secure`、`$UpCase`、`$Extend`；
  记录 24–35 覆盖 `$Quota`、`$ObjId`、`$Reparse`、`$RmMetadata`、`$Repair`、
  `$Deleted`、`$TxfLog`、`$Txf`、`$Tops` 和两个 TxF 日志容器。
- 记录 36–39 是本轮真正的新建/更新：`System Volume Information`（记录 36）
  的常驻 `$INDEX_ROOT` 新增 `IndexerVolumeGuid`（记录 38），同目录下
  `WPSettings.dat` 为记录 37。`IndexerVolumeGuid` 的 `$DATA` 是 76 字节
  UTF-16 字符串 `{D92A594D-404E-4DB9-9838-FEE788E455EB}`。
- 根目录 `$INDEX_ALLOCATION` 里已有 `System Volume Information` 条目，本轮写入
  主要是索引块头和 LSN 更新，不是新增根目录项。
- 29 笔写全部 4 KiB 对齐，单笔为 4 KiB、8 KiB 或 12 KiB；没有写 `$UpCase`、`$Boot`、
  `$BadClus` 的数据区，也没有写分区外区域。
- 其中 7 笔、28,672 字节（20.6%）的 payload 与格式化后的基线逐字节相同：
  `$AttrDef`、两页 `$Bitmap`、`$MFT:$BITMAP`、两页 `$Secure:$DATA` 和
  `$Secure` 索引。这些是纯元数据回写，没有内容变化。
- 脏 NTFS 镜像的识别阶段只有 15 笔、65,536 字节：`$LogFile` 49,152 字节
  （75%）、`$Repair`/`$RmMetadata` 等 MFT 记录 8,192 字节、根目录索引 4,096
  字节、`$MFT:$BITMAP` 4,096 字节；没有新建 `IndexerVolumeGuid`，也没有
  `$Secure` 和 `$Bitmap:$DATA` 写入。

这些写和 cache 放大的关系很直接：系统看到的是 29 笔 4–12 KiB 的分散元数据
写，总逻辑字节只有 139 KiB；cache 以 32 KiB 块回写时，每个块只要覆盖到 1 个
4 KiB 元数据页就要整块写出，于是客户端→服务端变成约 688 KiB（4.9 倍）。写放大
不是用户数据造成的，而是 **NTFS 元数据写粒度（4 KiB）与 cache 块粒度（32 KiB）
不匹配**。

## 8. 只读盘：默认旁路 vs 强制 cache

### 8.1 默认行为（只读盘旁路 cache）

用同一服务端的 `claim_code_ro` 挂载同一个 2 GiB NTFS 镜像，双向 1 Mbit/s，
`cache=false` 和 `cache=true` 各 7 轮：

| 场景 | `vol` 中位数 | `vol-disk` 中位数 |
| --- | ---: | ---: |
| 只读盘，cache=false | 7.86 s | 2.48 s |
| 只读盘，cache=true | 8.15 s | 2.51 s |

`cache=true` 时 `rust-cli` 的挂载输出固定为
`read_only=true, cache_enabled=false`；`host-media` 的默认 `bind` 在
`read_only == true` 时直接把 `cache_enabled` 归零并选择 Direct 路径。
服务端 pcap 也完全一致：

```text
C->S ReadAt: 40 笔，352,768 逻辑字节，1,440 frame 字节
S->C ReadAt: 40 笔，344,045 frame 字节
WriteAt:     0 笔
```

两组只读挂载的 pcap 请求数、逻辑字节、frame 字节和长度分布逐项相同，说明
`cache=true` 没有进入 cache 路径。7 轮中位数差 0.29 s（3.7%），两组分布重叠，
属于测量波动，不是 cache 拖慢。

### 8.2 强制只读 cache（`rocache=true`）

`rust-cli` 新增仅用于联调的 `auth ... rocache=true`，通过
`NetworkMedia::bind_with_cache_policy` 让只读盘也走 `CachedRw`。写路径仍在
`NetworkMedia::write_locked` 入口按 `read_only` 拒绝，cache 只承担读缓存。

同一镜像、双向 1 Mbit/s，`cache=false`（旁路）8 轮、`rocache=true` 7 轮：

| 场景 | `vol` 中位数 | `vol-disk` 中位数 |
| --- | ---: | ---: |
| 只读盘，cache=false | 8.67 s | 2.52 s |
| 只读盘，rocache=true | 9.76 s | 3.23 s |

强制 cache 后：

- `vol` 增加 1.09 s（12.6%），`vol-disk` 增加 0.71 s（28.3%）；
- 挂载输出为 `read_only=true, cache_enabled=true`；
- pcap 仍然 `WriteAt=0`，但读请求从 41 笔小读变成 13 笔 32 KiB 读：

```text
cache=false: 41 笔 ReadAt，356,864 逻辑字节，348,166 frame 字节
rocache=on : 13 笔 ReadAt，425,984 逻辑字节，426,309 frame 字节
             每笔都是 32768 字节
```

cache 读多取了 69,120 逻辑字节（+19.4%）和 78,143 wire 字节（+22.4%）。
多出的 78 KB 在 1 Mbit/s 上约 0.62 s，和实测 `vol-disk` 多出的 0.71 s 基本一致。
原因和写侧同源：NTFS 识别阶段是分散的小块元数据读，cache 按 32 KiB 整块
`LoadRemote`，把系统没有请求的相邻元数据也读回来。

结论：

- **默认只读盘不启用 cache，不会因为 `cache=true` 参数而变慢。**
- **如果显式强制只读盘走 cache，识别会变慢**；慢因是 32 KiB 读块对分散元数据的
  过度读取，不是写回，因为只读路径没有任何 `WriteAt`。
- 因而“cache 慢”不是单一写路径问题：可写盘以写放大为主，只读强制 cache 时以
  读放大为主；两者都指向 32 KiB 固定块粒度与 4 KiB NTFS 元数据不匹配。

## 9. 压缩对照

同一 2 GiB NTFS 镜像、双向 1 Mbit/s、`cache=true`：

- 读写盘：`claim_code_rw`；
- 只读盘：`claim_code_ro` + `rocache=true`，确保 cache 真的启用；
- 服务端 `network.compression_enabled` 在开/关之间切换，客户端对应
  `nc compress=true|false`；
- 打开时协商结果 `client=[0 1 2 3] server=[0 1 2 3] selected=3`。

| 场景 | 压缩 | `vol` 中位数 | `vol-disk` 中位数 | `disk` 中位数 |
| --- | --- | ---: | ---: | ---: |
| 读写盘，cache=true | 关 | 11.61 s | 5.85 s | 5.59 s |
| 读写盘，cache=true | 开 | 5.83 s | 0.35 s | 5.58 s |
| 只读盘，rocache=true | 关 | 9.11 s | 2.98 s | 6.13 s |
| 只读盘，rocache=true | 开 | 6.54 s | 0.22 s | 6.31 s |

`disk` 是轮询开始到 `Get-Disk` 出现 YumeDisk 的时间，四种场景接近，说明压缩
主要影响磁盘出现后的 NTFS 识别阶段，不影响认证、开会话和建盘。

wire 字节：

| 场景 | 压缩 | 读 frame 字节（服务端→客户端） | 写 frame 字节（客户端→服务端） |
| --- | --- | ---: | ---: |
| 读写盘，cache=true | 关 | 557,845 | 688,905 |
| 读写盘，cache=true | 开 | 19,071 | 14,779 |
| 只读盘，rocache=true | 关 | 426,309 | 0 |
| 只读盘，rocache=true | 开 | 17,804 | 0 |

压缩把 wire 字节压到关压缩时的约 2%–4%；对应的 `vol-disk` 也降到约 4%–7%：

- 读写盘：`vol` 降低约 50%，`vol-disk` 从 5.85 s 降到 0.35 s；
- 只读盘：`vol` 降低约 28%，`vol-disk` 从 2.98 s 降到 0.22 s。

结论：在 1 Mbit/s 这类慢链路上，压缩对识别阶段的收益远大于 cache 块大小的影响。
cache 的 32 KiB 读块仍会多取元数据，但压缩后这些块大多是 `SOLID_BYTE` 或
zstd 小块，wire 成本很低。压缩不能替代修 cache 的写放大，但在慢链路上应作为
默认优先项之一。

## 10. 下一步

修复方向应按证据收窄到 **块粒度与 RMW**，而不是只改读或只改写：

- 小写不再整块读回再整块写回，只物化实际覆盖区间；
- 慢链路上按链路容量降低块大小，使一次读块/RMW 的往返字节下降；
- 只读 cache 至少不要按整块拉取远超请求范围的元数据；读合并只在连续命中时保留；
- 慢链路默认开压缩：它把识别阶段 wire 压到 2%–4%，但不能消除 cache 写放大，
  两者应同时保留。

在选定一种实现前，不改 `cache` 代码；本轮只提交测量工具和结论。

## 11. 复现入口

- 磁盘抓包：`rust-cli debug capture start|stop|status`，格式见
  [rust-cli 网络实现](../projects/rust-cli/network.md) 的 `.ydcap` 一节。
- 离线分析：`tools/analyze_yumedisk_io.py`。
- NTFS 结构归属：`tools/analyze_ntfs_writes.py`，需要和服务端镜像放在同一台机器：

  ```bash
  python3 tools/analyze_ntfs_writes.py \
      --image /dev/shm/yumedisk-analysis.img \
      --ydcap s3-cf-r1.ydcap
  ```

  工具解析 MBR 分区偏移、boot sector、`$MFT` 数据 run 和所有非常驻属性，把每笔
  写映射到文件/属性和 MFT 记录；同目录的 `FILE` / `INDX` / `RCRD` / `RSTR`
  payload 会额外解码。
- 服务端限速与抓包命令沿用
  [联调环境说明](../development/joint-debugging-environment.md) 的 `tcpdump` 约定；
  1 Mbit/s 限速脚本为本轮临时脚本，未纳入仓库。
