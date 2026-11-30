# Cache / 压缩对文件系统识别时间的影响矩阵（2026-11-30）

状态：测试计划已定，待执行。

## 1. 目的

系统化测量 cache 和压缩对“磁盘出现后，系统完成文件系统识别并显示盘符”这段
时间的影响，覆盖读写盘、只读盘、本地慢链路和公网链路。

本文只定义正式矩阵、指标和执行约束；具体机器入口、WebDAV、storer 部署见
[联调环境说明](../development/joint-debugging-environment.md)。

## 2. 指标

主指标：

```text
T_recognition = T_ntfs_letter - T_disk
```

- `T_disk`：`Get-Disk` 第一次看到 2 GiB `YumeDisk` 的时间。
- `T_ntfs_letter`：该盘已有盘符，且 `Get-Volume -DriveLetter <letter>` 返回
  `FileSystem=NTFS` 的时间。
- `T_recognition` 是“磁盘出现 → 文件系统识别完成并显示盘符”的耗时。

辅助阶段：

```text
T_auth_to_disk   = T_disk - T_auth_sent
T_disk_to_letter = T_letter - T_disk
T_letter_to_ntfs = T_ntfs_letter - T_letter
```

- `T_letter` 只表示盘符出现，不要求文件系统已经是 NTFS。
- Windows 可能先短暂识别成 FAT16，再切换到 NTFS；主指标必须等 NTFS。
- 轮询间隔 50–100 ms，沿用 `watch-mount.ps1` 的 `watch_start` / `disk` /
  `partition` / `volume` 记录。
- 每个单元格先跑 3 轮；如果 `max(T_recognition) - min(T_recognition)` 超过
  中位数的 50%，补到 5 轮。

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

| 链路 | 配置 |
| --- | --- |
| L0 | 双向不限速 |
| L1 | 仅限制 服务端→客户端 1 Mbps |
| L2 | 仅限制 客户端→服务端 1 Mbps |
| L3 | 双向 1 Mbps |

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

## 5. 执行步骤

每个单元格：

1. 准备服务端：
   - 读写场景：恢复 `clean.img`，重启 `storer`；
   - 只读场景：保持同一份镜像，不重启也可以；
   - 按配置设置 `compression_enabled` 并重启 `storer`（同一压缩分组内只重启一次）。
2. 设置链路：本地按 L0–L3 执行 `tcctl.sh clear|sc|cs|both`；公网不做 `tc`。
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
- `link_profile`：`L0`–`L3` / `P0`。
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

- 选 C2/L3（读写、cache 开、压缩关）和 C6/L3（只读、cache 开、压缩关）；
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

## 8. 结果表

每个单元格填 3 轮的中位数（括号内为 min–max）。`T_recognition` 单位 ms。

### 8.1 本地

| 配置 | L0 | L1 | L2 | L3 |
| --- | ---: | ---: | ---: | ---: |
| C1 读写 / cache 开 / 压缩开 | 待测 | 待测 | 待测 | 待测 |
| C2 读写 / cache 开 / 压缩关 | 待测 | 待测 | 待测 | 待测 |
| C3 读写 / cache 关 / 压缩开 | 待测 | 待测 | 待测 | 待测 |
| C4 读写 / cache 关 / 压缩关 | 待测 | 待测 | 待测 | 待测 |
| C5 只读 / cache 开 / 压缩开 | 待测 | 待测 | 待测 | 待测 |
| C6 只读 / cache 开 / 压缩关 | 待测 | 待测 | 待测 | 待测 |
| C7 只读 / cache 关 / 压缩开 | 待测 | 待测 | 待测 | 待测 |
| C8 只读 / cache 关 / 压缩关 | 待测 | 待测 | 待测 | 待测 |

### 8.2 公网

| 配置 | P0 |
| --- | ---: |
| C1 读写 / cache 开 / 压缩开 | 待测 |
| C2 读写 / cache 开 / 压缩关 | 待测 |
| C3 读写 / cache 关 / 压缩开 | 待测 |
| C4 读写 / cache 关 / 压缩关 | 待测 |
| C5 只读 / cache 开 / 压缩开 | 待测 |
| C6 只读 / cache 开 / 压缩关 | 待测 |
| C7 只读 / cache 关 / 压缩开 | 待测 |
| C8 只读 / cache 关 / 压缩关 | 待测 |

### 8.3 辅助阶段

结果表旁边附 `disk`、`disk_to_letter`、`letter_to_ntfs` 的中位数，用于判断
变化发生在盘符出现前还是 NTFS 识别阶段。

## 9. 分析问题

1. 同一链路下，开 cache 相对关 cache 的 `T_recognition` 差多少；方向是否随
   L1/L2 改变。
2. 压缩对读写盘和只读盘的收益是否一致；压缩后 cache 的读过度获取是否仍可见。
3. 只读盘 `rocache=true` 与只读旁路的差，是否仍由 32 KiB 读块过度获取解释。
4. `T_recognition` 变化主要落在 `T_disk_to_letter` 还是 `T_letter_to_ntfs`。
5. 公网 P0 与本地 L0 的差异，是否能用 RTT/吞吐基线解释。
6. 同一配置在 L0 与 L1–L3 下的排序是否稳定；是否存在方向反转。

## 10. 约束

- 读写场景每轮必须恢复同一份干净镜像；只读场景不写回。
- 每个单元格重启 `rust-cli`，避免卷缓存和会话状态跨格污染。
- 压缩切换必须重启 `storer`；不要把“客户端 `nc compress=true` 但服务端仍
  压缩关”当成压缩结果。
- 公网结果必须单列，不能和本地 tmpfs 结果直接比较绝对时间。
- 原始 watcher CSV、`.ydcap`、pcap 放 `tmp/cache-compression-matrix/`，
  不提交大文件；只提交汇总表和本文档。
