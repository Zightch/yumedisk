# Cache / 压缩对文件系统识别时间的影响矩阵（2026-11-30）

> 历史验证记录：本文记录当时构建的测量结果与结论，正文中的 `Media::read_locked` / `write_locked`、`DiskSessionAtIo`、`AtIo` 等是当时接口或内部名称；当前公共接口为 `ByteIo` 的 `read_at`、`write_at`、`fill_range`、`flush`（见 [ByteIO SDK 与绑定](../public/byteio-sdk.md)），本文正文保持当时记录，未按新名称回写或重新测量。


状态：已执行（2026-12-01），本地 L0–L3 与公网 P0 结果见第 8 节。

> 链路口径：本文所有裸写 `L3` 均指 **L3a（双向 1 Mbps，两个 flow 共享 2 Mbps，
> 2026-11-30 定义、2026-12-01 执行）**；规范链路表见
> [`docs/development/performance-metrics.md`](../development/performance-metrics.md#7-规范链路表)。
> L1/L2 的 1 Mbps 方向口径也只适用于本文轮次。

## 1. 目的

系统化测量 cache 和压缩对“磁盘出现后，系统完成文件系统识别并显示盘符”这段
时间的影响，覆盖读写盘、只读盘、本地慢链路和公网链路。

本文只定义正式矩阵、指标和执行约束；具体机器入口、WebDAV、storer 部署见
[联调环境说明](../development/joint-debugging-environment.md)。

## 2. 指标

指标定义（`T_recognition`、`T_disk`、`T_ntfs_letter`、`T_auth_to_disk`、
`T_disk_to_letter`、`T_letter_to_ntfs`）已统一到
[`docs/development/performance-metrics.md`](../development/performance-metrics.md#6-识别类指标定义)。

本轮执行口径：每个单元格先跑 3 轮；如果 `max(T_recognition) - min(T_recognition)`
超过中位数的 50%，补到 5 轮。轮询间隔 50–100 ms，沿用 `watch-mount.ps1` 的
`watch_start` / `disk` / `partition` / `volume` 记录；主指标必须等到 NTFS。

## 3. 测试矩阵

### 3.1 配置

| # | 读写 | cache | 压缩 | rust-cli 挂载参数 |
| --- | --- | --- | --- | --- |
| C1 | 读写 | 开 | 开 | `auth ... cache=true` + `nc compress=true` |
| C2 | 读写 | 开 | 关 | `auth ... cache=true` + `nc compress=false` |
| C3 | 读写 | 关 | 开 | `auth ... cache=false` + `nc compress=true` |
| C4 | 读写 | 关 | 关 | `auth ... cache=false` + `nc compress=false` |
| C5 | 只读 | 开 | 开 | `auth ... cache=true rocache=true` + 压缩开 |
| C6 | 只读 | 开 | 关 | `auth ... cache=true rocache=true` + 压缩关 |
| C7 | 只读 | 关 | 开 | `auth ... cache=false` + 压缩开 |
| C8 | 只读 | 关 | 关 | `auth ... cache=false` + 压缩关 |

只读开 cache 仅 `rust-cli` 支持，通过 `rocache=true` 进入只读 `CachedRw`；
默认 `tauri-client` 不启用这条路径。

### 3.2 链路

本地侧（`vm_win11` → `vm_debian`）：

本节定义于 2026-11-30、执行于 2026-12-01；下表 `L3` 即规范表中的
**L3a（双向 1 Mbps，2026-11-30 口径）**，规范链路表见
[`docs/development/performance-metrics.md`](../development/performance-metrics.md#7-规范链路表)。

| 链路 | 配置 |
| --- | --- |
| L0 | 双向不限速 |
| L1 | 仅限制 服务端→客户端 1 Mbps（2026-11-30 口径） |
| L2 | 仅限制 客户端→服务端 1 Mbps（2026-11-30 口径） |
| L3 | 双向 1 Mbps（即 L3a；两个 flow 共享 2 Mbps，单流约 1 Mbps） |

公网侧（`vm_win11` → `sccd.staticplant.top`）：

| 链路 | 配置 |
| --- | --- |
| P0 | 公网链路，不做 `tc` 限速 |

合计 8 配置 × 5 链路 = 40 个单元格；每格 3 轮，共 120 次挂载。

## 4. 环境基线

### 4.1 本地

- 客户端：`vm_win11`，`rust-cli` 带 `rocache` 的构建。
- 服务端：`vm_debian`，`storer` whole 模式。
- 介质：2 GiB MBR + NTFS 镜像放独立 tmpfs；读写场景每轮恢复同一份
  `clean.img`，只读场景不恢复。
- cache 参数：默认 `block_size_bytes=4096`、`readahead_bytes=32768`，其余默认值不变。
- 压缩：服务端 `network.compression_enabled` 切换，客户端 `nc compress`
  对应切换；每轮记录服务端日志的
  `compact renegotiate: ... selected=N`。
- 链路：`ens36` egress + ingress/ifb0，1 Mbps，`tbf burst 32kbit latency 400ms`。

### 4.2 公网

- 服务端：`sccd.staticplant.top:10742`，`storer` whole 模式。
- 介质：`storage_file_path=/srv/yume-storer/disk.img`，2 GiB MBR + NTFS；
  公网主机 `/dev/shm` 只有 64 MiB，不能用它放镜像。
- 不做 `tc` 限速。
- 每轮记录 `ping` RTT 和一次 16–64 MiB HTTP 上传/下载吞吐，作为公网波动基线。
- 公网结果必须标注“服务端文件后端”，不能和本地 tmpfs 结果无条件横比。

### 4.3 本轮执行说明（2026-12-01）

本轮按“2 个盘 + 2 个 storer 并行”的方式跑，缩短墙钟时间，同时控制内存：

- 客户端：同一个 `rust-cli` 进程挂两个 target（target 0 读写、target 1 只读），
  两次 `auth` 间隔 2 s；每轮重新启动 `rust-cli`。
- 服务端：`vm_debian` 上两个 `storer`（`9736`/`9737`），各自使用
  `/dev/shm/baseA.img`、`/dev/shm/baseB.img`；读写盘每轮从
  `matrix/clean.img` 恢复，只读盘不恢复。
- 本地 L1–L3（`L3` 即 L3a，见
  [规范链路表](../development/performance-metrics.md#7-规范链路表)）：两个 flow 共享同一条 `ens36` qdisc，因此限速值取 **2 Mbps**，
  使每个 flow 平均约 1 Mbps；L0 不限速。该口径与单流 1 Mbps 不完全等价，
  L1–L3 的数字按“双流共享 2 Mbps”解读。
- 公网 P0：`sccd.staticplant.top` 上两个 `storer`（`10742`/`10743`），镜像放
  `/srv/yume-storer`（overlay，非 tmpfs），不做 `tc`；客户端抓 `.ydcap`，
  服务端 `eth0` 按端口分别抓 pcap。
- 公网基线（同一时段）：`ping` 平均 66 ms（32–106 ms，0% 丢包）；
  32 MiB HTTP 下载 6.31 s（约 5.3 MB/s），上传 12.18 s（约 2.76 MB/s）。
- 公网镜像先通过一次 Windows 读写挂载完成 NTFS 初始化，再作为只读 clean 镜像；
  直接用 `mkntfs` 新格式化的镜像在只读挂载时停在分区阶段、不出现 NTFS 卷。
- cache 参数保持默认：`block_size_bytes=4096`、`readahead_bytes=32768`、
  `bigread=bigwrite=64 KiB`；每轮记录 `mounted ... cache_enabled=` 实际值。

## 5. 执行步骤

每个单元格：

1. 准备服务端：
   - 读写场景：恢复 `clean.img`，重启 `storer`；
   - 只读场景：保持同一份镜像，不重启也可以；
   - 按配置设置 `compression_enabled` 并重启 `storer`（同一压缩分组内只重启一次）。
2. 设置链路：本地按 L0–L3 执行 `tcctl.sh clear|sc|cs|both`（`L3` 即 L3a）；公网不做 `tc`。
3. 重启 `rust-cli`，确认没有残留 target。
4. 启动本轮采集：
   - 客户端磁盘抓包：
     ```text
     debug capture start path=<capture_dir>\<run_id>.ydcap
     ```
   - 服务端网络抓包（本地为 `ens36`，公网为目标网卡，先用 `tcpdump -D` 确认）：
     ```bash
     tcpdump -i <iface> -s 0 -w <capture_dir>/<run_id>.pcap 'tcp port <port>'
     ```
   - 两侧都记录开始墙钟时间；磁盘抓包记录系统读写请求，网络抓包只保留
     `ReadAt` / `WriteAt` 所在 TCP 连接。
5. 启动 watcher：
   ```powershell
   pwsh -NoProfile -File C:\yume-cachetest\watch-mount.ps1 `
     -Out C:\yume-cachetest\out\<run_id>.csv -TimeoutSeconds 120
   ```
6. 客户端设置压缩并挂载：
   ```text
   nc compress=<true|false>
   auth zydn://<server>:<port> <claim_code> cache=<true|false> [rocache=true]
   ```
7. watcher 等到 `volume` 或超时；记录 `disk` / `partition` / `volume` 时间。
8. 收尾：
   - `debug capture stop`；
   - 停止服务端 `tcpdump`，确认 pcap 完整落盘；
   - `rm target=0`；
   - 读写场景在下一轮前恢复镜像；只读场景核对镜像 SHA-256 未变化。
9. 每轮结束记录 storer 协商日志、抓包路径和异常；所有单元格都保留
   `.ydcap` 和 pcap，不只保留关键单元格。

## 6. 数据格式

每轮一行 CSV：

```text
run_id,date,server_kind,link_profile,rw_mode,cache_requested,cache_enabled_actual,
rocache,compression_requested,compression_selected,image_state,round,
disk_ts,letter_ts,ntfs_ts,auth_to_disk_ms,disk_to_letter_ms,letter_to_ntfs_ms,
recognition_ms,ydcap_path,pcap_path,image_before,image_after,notes
```

字段约定：

- `server_kind`：`local` / `public`。
- `link_profile`：`L0`–`L3`（`L3` 即 L3a） / `P0`。
- `rw_mode`：`rw` / `ro`。
- `cache_enabled_actual`：以 `mounted ... cache_enabled=` 输出为准。
- `compression_selected`：服务端日志的 `selected=N`。
- `image_state`：`clean` / `dirty` / `ro`。
- 时间统一用 Unix epoch 毫秒；`*_ms` 为派生的毫秒值。

## 7. 扩展指标与分析手段

时间指标只回答“慢多少”；本节定义“慢在哪、慢在什么数据上”。每个单元格同时
采集磁盘活动、网络流量和文件系统镜像，三者按同一轮 `run_id` 归档。

### 7.1 采集物

每轮固定保留：

| 采集物 | 来源 | 内容 |
| --- | --- | --- |
| `<run_id>.ydcap` | `rust-cli debug capture` | `Media::read_locked` / `write_locked` 的操作、偏移、长度、数据、起止时间、耗时 |
| `<run_id>.pcap` | 服务端 `tcpdump` | 目标 `ReadAt` / `WriteAt` 请求和响应，含压缩后的实际 wire 字节 |
| `<run_id>.csv` | watcher | `disk` / `partition` / `volume` 时间 |
| `clean.img` / `after.img` | 服务端 | 读写场景的挂载前/后镜像；只读场景只保留一份并核对哈希 |
| `storer.log` 片段 | 服务端 | `compact renegotiate: ... selected=N` |

对齐原则：

- 客户端事件统一用客户端墙钟：watcher、`.ydcap` 的 `start_unix_ns` 可直接相减。
- 服务端 pcap 用服务端墙钟；跨机绝对时间不直接相减。pcap 内部用 request id
  和 TCP 流配对请求/响应，计算服务端看到的方向、字节和 RTT。
- 不把 pcap 的绝对时间和 watcher 的绝对时间混用；只用它们各自的时间差和
  请求序列。

### 7.2 派生指标

磁盘侧（`.ydcap`）：

| 指标 | 定义 |
| --- | --- |
| `disk_read_reqs` / `disk_write_reqs` | 系统读写请求数 |
| `disk_read_logical` / `disk_write_logical` | 请求逻辑字节 |
| `disk_read_p50/p95` / `disk_write_p50/p95` | 单笔 `Media` 调用耗时 |
| `disk_media_busy` | 所有请求区间的并集时长 |
| `disk_media_share` | `disk_media_busy / T_recognition` |

网络侧（pcap）：

| 指标 | 定义 |
| --- | --- |
| `net_read_frames` / `net_write_frames` | `ReadAt` / `WriteAt` 请求数 |
| `net_read_logical` / `net_write_logical` | 请求携带的逻辑字节 |
| `net_read_wire` / `net_write_wire` | 压缩后 frame 字节（含协议头） |
| `read_overfetch` | `net_read_logical / disk_read_logical` |
| `read_wire_amp` | `net_read_wire / disk_read_logical` |
| `write_wire_amp` | `net_write_wire / disk_write_logical` |
| `total_wire_per_logical` | `(net_read_wire + net_write_wire) / (disk_read_logical + disk_write_logical)` |
| `rmw_candidates` | 同 session 内与近期 `ReadAt` 重叠的 `WriteAt` 数 |
| `write_32k_blocks` | 32 KiB 整倍数写请求数 |
| `compress_ratio_read/write` | `net_*_wire / net_*_logical` |

文件系统侧：

| 指标 | 定义 |
| --- | --- |
| `ntfs_write_targets` | 写逻辑字节按 `$LogFile` / `$MFT` / `$Bitmap` / `$Secure` / 索引 / 其他归属 |
| `ntfs_read_targets` | 读逻辑字节按同一套 NTFS run 归属 |
| `image_changed_bytes` | `after.img` 与 `clean.img` 的差异字节数 |
| `image_changed_clusters` | 差异按簇聚合后的簇数 |
| `mft_records_written` | 发生的 MFT 记录号及文件名 |
| `index_blocks_written` | 根目录/`$Secure` 等索引块写入次数 |

阶段关联：

| 指标 | 定义 |
| --- | --- |
| `media_busy_before_letter` | `T_disk..T_letter` 内 `Media` 请求区间并集 |
| `media_busy_after_letter` | `T_letter..T_ntfs_letter` 内 `Media` 请求区间并集 |
| `wire_before_letter` / `wire_after_letter` | 按 pcap 时间切片统计的 wire 字节 |

前两个用客户端 `.ydcap` 与 watcher 同钟计算；wire 切片只用 pcap 内部时间，
跨机不强行对齐。

### 7.3 文件系统归属

写归属：

```bash
python3 tools/analyze_ntfs_writes.py \
  --image <clean-or-ro.img> \
  --ydcap <run_id>.ydcap
```

当前工具输出每条写的文件/属性、MFT 记录号、`FILE` / `INDX` / `RCRD` / `RSTR`
解码和写目标汇总；用它回答“cache 放大的是 `$LogFile`、MFT、位图还是安全流”。

读归属：

- 读请求和写请求使用同一套 NTFS run 映射；对每条读的起始偏移调用
  `NtfsImage.owner(offset)`，按文件/属性累计逻辑字节。
- 执行矩阵前需在 `analyze_ntfs_writes.py` 增加 `reads by owner` 输出（当前
  版本先输出写归属和读写计数）；在补齐前，不能只凭 pcap 的 32 KiB 块大小
  推断读目标。
- 读归属重点看：`$MFT`、`$LogFile`、`$Bitmap`、`$Secure`、根目录
  `$INDEX_ALLOCATION`。只读强制 cache 的读放大应能落到具体结构。

镜像差异：

- 读写场景保留 `clean.img` 和挂载后的 `after.img`；用 `cmp` 或 Python 按簇
  比较，把差异簇映射到 NTFS 文件/属性。
- 只读场景在挂载前后计算镜像 SHA-256，必须一致；不一致说明只读链路发生了
  写，结果作废。

### 7.4 分析输出

每个单元格生成：

```text
<run_id>.ydcap
<run_id>.pcap
<run_id>.csv
<run_id>.io.csv             # pcap 逐帧：时间、方向、op、offset、length、wire、request_id
<run_id>.ntfs_writes.txt    # 写归属和 payload 解码
<run_id>.ntfs_reads.txt     # 读归属（补齐工具后）
<run_id>.image_diff.txt     # 读写场景的镜像差异
<run_id>.summary.json       # 7.2 的全部指标
```

`summary.json` 至少包含：配置、链路、轮次、`T_recognition`、三个阶段时间、
磁盘/网络读写计数与字节、`read_overfetch`、`write_wire_amp`、`rmw_candidates`、
`compress_ratio_*`、`ntfs_*_targets`、capture 开销标记。

### 7.5 抓包开销标定

磁盘抓包和 pcap 本身会改变时序，正式矩阵前先做一组开销标定：

- 选 C2/L3a（读写、cache 开、压缩关）和 C6/L3a（只读、cache 开、压缩关）；
- 每个场景各跑 3 轮 capture=on 和 3 轮 capture=off；
- 记录 `T_recognition` 中位数差；
- 如果差超过 10%，报告中单列抓包开销；矩阵内所有单元格保持 capture=on，
  只用相对比较，不用绝对时间跨 capture 状态比较。

### 7.6 读写分析要回答的问题

1. cache=true 时 `write_wire_amp` 和 `rmw_candidates` 是否随配置上升；
   额外 wire 字节主要落在 `$LogFile`、MFT 还是位图。
2. cache=true 只读时 `read_overfetch` 是否大于 1；多取的逻辑字节对应哪些
   NTFS 结构，是否集中在 MFT/日志的相邻块。
3. 压缩后 `compress_ratio_*` 在不同目标上是否差异很大；零块、MFT、日志、
   安全流的压缩率分别是多少。
4. `disk_media_share` 高而 wire 字节不增，说明时间在客户端本地排队/处理；
   `wire_*` 按比例增长，说明时间在链路传输。
5. L1/L2 的方向差异能否分别由 `read_overfetch` 和 `write_wire_amp` 解释。
6. 公网 P0 的额外时间能否由 RTT、重传和 `total_wire_per_logical` 解释。

## 8. 结果

数据采集于 2026-12-01。每格为 3 轮中位数（括号内 min–max），单位 ms。
L1–L3 为“两个 flow 共享 2 Mbps”，其中 `L3` 即规范链路表的 **L3a（双向 1 Mbps，
2026-11-30 口径）**；公网 P0 不做限速，口径见 4.3。规范链路表见
[`docs/development/performance-metrics.md`](../development/performance-metrics.md#7-规范链路表)。

### 8.1 `T_recognition`（本地）

| 配置 | L0 | L1 | L2 | L3 |
| --- | ---: | ---: | ---: | ---: |
| C1 读写 / cache 开 / 压缩开 | 213 (207–240) | 171 (148–266) | 189 (163–215) | 154 (150–203) |
| C2 读写 / cache 开 / 压缩关 | 199 (195–228) | 640 (313–712) | 213 (170–222) | 722 (717–1085) |
| C3 读写 / cache 关 / 压缩开 | 191 (179–219) | 263 (193–314) | 183 (168–204) | 190 (169–256) |
| C4 读写 / cache 关 / 压缩关 | 207 (175–211) | 612 (336–2638) | 179 (151–213) | 597 (325–663) |
| C5 只读 / cache 开 / 压缩开 | 178 (159–218) | 132 (93–168) | 111 (109–115) | 109 (105–115) |
| C6 只读 / cache 开 / 压缩关 | 100 (97–108) | 111 (87–269) | 109 (106–125) | 111 (109–127) |
| C7 只读 / cache 关 / 压缩开 | 152 (120–203) | 105 (86–139) | 103 (92–133) | 102 (98–118) |
| C8 只读 / cache 关 / 压缩关 | 114 (95–117) | 104 (93–331) | 100 (99–105) | 141 (140–143) |

### 8.2 `T_recognition`（公网 P0）

| 配置 | P0 |
| --- | ---: |
| C1 读写 / cache 开 / 压缩开 | 5292 (5263–5860) |
| C2 读写 / cache 开 / 压缩关 | 5225 (5186–6247) |
| C3 读写 / cache 关 / 压缩开 | 7600 (7237–7741) |
| C4 读写 / cache 关 / 压缩关 | 7448 (6286–8285) |
| C5 只读 / cache 开 / 压缩开 | 118 (108–120) |
| C6 只读 / cache 开 / 压缩关 | 107 (98–110) |
| C7 只读 / cache 关 / 压缩开 | 231 (224–244) |
| C8 只读 / cache 关 / 压缩关 | 346 (329–400) |

C4/C8 的第三次采样在原始批次里遇到一次公网会话握手停滞，单独重跑补齐；
表中 C4 的 min–max 合并了三次成功采样。

### 8.3 `T_auth_to_ntfs`（认证发出 → NTFS 卷）

`T_recognition` 只覆盖“磁盘在 `Get-Disk` 可见之后”的尾段；本轮观察到
`T_disk - T_auth_sent` 本地约 2 s、公网约 7–15 s，因此再给出整段耗时：

| 配置 | L0 | L1 | L2 | L3 | P0 |
| --- | ---: | ---: | ---: | ---: | ---: |
| C1 | 2627 | 2286 | 2337 | 2163 | 7328 |
| C2 | 2748 | 2761 | 2465 | 2961 | 7343 |
| C3 | 2927 | 2460 | 2402 | 2575 | 9327 |
| C4 | 2258 | 2634 | 2154 | 2560 | 8884 |
| C5 | 756 | 541 | 602 | 520 | 6906 |
| C6 | 796 | 2361 | 624 | 2436 | 7158 |
| C7 | 1082 | 811 | 752 | 626 | 8155 |
| C8 | 583 | 2504 | 487 | 2232 | 8310 |

只读盘的两条流会互相排队：C6/C8 在 L1/L3 的 `T_auth_to_ntfs` 明显高于 L0/L2，
这是两个挂载并发时 target 1 的会话/枚举被 target 0 抢占，不是单流固有开销。

### 8.4 L0 扩展指标（每配置 3 轮中位数）

| 配置 | disk 读/写 req | net 读/写 frames | net 读逻辑 | net 读 wire | read_overfetch | read_wire_amp | write_wire_amp | 压缩比 读/写 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| C1 | 59 / 13 | 54 / 8 | 827 KB | 33.5 KB | 1.05 | 0.043 | 0.096 | 0.040 / 0.100 |
| C2 | 59 / 12 | 54 / 8 | 799 KB | 536 KB | 1.02 | 0.682 | 0.933 | 0.671 / 1.010 |
| C3 | 59 / 13 | 60 / 13 | 785 KB | 41.9 KB | 1.00 | 0.053 | 0.125 | 0.053 / 0.125 |
| C4 | 59 / 13 | 60 / 13 | 785 KB | 564 KB | 1.00 | 0.718 | 1.015 | 0.718 / 1.015 |
| C5 | 38 / 0 | 27 / 0 | 381 KB | 25.3 KB | 1.07 | 0.071 | – | 0.066 / – |
| C6 | 38 / 0 | 27 / 0 | 381 KB | 329 KB | 1.07 | 0.923 | – | 0.865 / – |
| C7 | 38 / 0 | 39 / 0 | 357 KB | 36.6 KB | 1.00 | 0.103 | – | 0.103 / – |
| C8 | 38 / 0 | 39 / 0 | 357 KB | 350 KB | 1.00 | 0.979 | – | 0.979 / – |

补充观察：

- 压缩把读写 wire 压到逻辑字节的 4%–12%（MFT/`$LogFile`/位图零块占主导）；
  C2 的写 wire 约为逻辑的 93%，与 C4 的 102% 接近，说明 cache 的 flush 合并没有
  明显放大写字节。
- cache 读 overfetch 只有 1.02–1.07（4 KiB 块 + 32 KiB readahead），远低于旧
  32 KiB 块模型；只读 cache 把网络读请求从 39 降到 27，但多读了约 6.7% 字节。
- `disk_media_busy / T_recognition` 在 8.4 没有单列：本轮所有 I/O 基本发生在
  `Get-Disk` 首次可见之前，识别窗口内 I/O 并集接近 0；用 `T_auth_to_ntfs` 的
  窗口统计才有意义，后续分析工具应按 `auth_to_ntfs` 切片。

### 8.5 采集与异常

- 每轮保留 `.ydcap`、两个端口 pcap、watcher CSV 和轮次 JSON；原始文件在
  `tmp/cache-matrix/`，不入库。
- 本地 L1 C2/C4 三个样本离散度超过 50%，补跑到 5 轮；C4 仍有一个 2638 ms 的
  离群样本，表中保留 min–max。
- 公网 P0 的 C4C8 原始第三次采样失败：storer 接受了 TCP 连接但没有完成 session
  握手，target 1 未挂载；重启两个 storer 后单独重跑成功。
- P0 使用 overlay 文件后端，绝对值不能与本地 tmpfs 直接横比。

## 9. 分析结论

本节 `L3` 均指 **L3a（双向 1 Mbps，2026-11-30 口径）**，规范链路表见
[`docs/development/performance-metrics.md`](../development/performance-metrics.md#7-规范链路表)。

1. **压缩是本地限速链路上的主导因素。** 未压缩时单轮识别要传 535–564 KB
   读 wire；压缩后只有 33–42 KB。L1 下 C2（cache 开、压缩关）640 ms，
   C1（cache 开、压缩开）171 ms；L3 下 C4 597 ms、C3 190 ms。
2. **cache 本身在压缩开启时是正收益。** C1 相对 C3：L1 171 vs 263 ms，
   L3 154 vs 190 ms；压缩后的数据量小，cache 的 4 KiB 块和 readahead 不再
   被下行带宽放大。
3. **cache + 无压缩在限速链路上略慢于直通。** C2 相对 C4：L3 722 vs 597 ms
   （+21%），L1 640 vs 612 ms（+5%）；read_overfetch 只有 1.02，慢主要来自
   写路径的额外往返/顺序，而不是读字节放大。L2（只限客户端→服务端）两者
   接近（213 vs 179 ms），说明下行读放大是 L1/L3 差异的主因。
4. **只读盘在局域网内 cache 与直通接近，在公网 cache 明显占优。**
   L0：C5/C6 100–178 ms，C7/C8 114–152 ms，差异在噪声范围内；
   P0：C5/C6 107–118 ms，C7/C8 231–346 ms，cache 把尾段识别时间降了 2–3 倍，
   `T_auth_to_ntfs` 也从 8.2–8.3 s 降到 6.9–7.2 s。
5. **公网读写盘 cache 是正收益，压缩不是。** C1/C2 5.2–5.3 s，C3/C4
   6.9–7.6 s；cache 减少约 25%–30%。C1 与 C2 基本持平、C3 与 C4 互有高低，
   说明公网带宽足够时压缩收益被 RTT 和挂载开销掩盖。
6. **指标口径需要注意。** `T_recognition` 只测到“磁盘可见→NTFS”这一段，
   本地约 0.1–0.7 s，而真正的挂载/枚举 I/O 发生在 `T_disk` 之前；
   讨论“挂载慢不慢”应同时看 8.3 的 `T_auth_to_ntfs`。
7. **方向性结论稳定。** L1（服务端→客户端限速）和 L3（双向）都表现为
   “压缩 > 无压缩、cache 压缩时正收益、cache 无压缩时略负”；L2（客户端→服务端
   限速）几乎不受影响，说明本轮瓶颈主要在服务端→客户端读方向，与旧结论一致。

## 10. 约束

- 读写场景每轮必须恢复同一份干净镜像；只读场景不写回。
- 每个单元格重启 `rust-cli`，避免卷缓存和会话状态跨格污染。
- 压缩切换必须重启 `storer`；不要把“客户端 `nc compress=true` 但服务端仍
  压缩关”当成压缩结果。
- 公网结果必须单列，不能和本地 tmpfs 结果直接比较绝对时间。
- 原始 watcher CSV、`.ydcap`、pcap 放 `tmp/cache-compression-matrix/`，
  不提交大文件；只提交汇总表和本文档。
