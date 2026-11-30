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
- cache 参数：默认 `block_size_bytes=32768`，其余默认值不变。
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
4. 启动 watcher：
   ```powershell
   pwsh -NoProfile -File C:\yume-cachetest\watch-mount.ps1 `
     -Out C:\yume-cachetest\out\<run_id>.csv -TimeoutSeconds 120
   ```
5. 客户端设置压缩并挂载：
   ```text
   nc compress=<true|false>
   auth zydn://<server>:<port> <claim_code> cache=<true|false> [rocache=true]
   ```
6. watcher 等到 `volume` 或超时；记录 `disk` / `partition` / `volume` 时间。
7. `debug capture` 至少保存一份 `.ydcap`；关键单元格同时保存服务端 pcap。
8. `rm target=0`；读写场景在下一轮前恢复镜像。
9. 每轮结束记录 storer 协商日志和异常。

## 6. 数据格式

每轮一行 CSV：

```text
run_id,date,server_kind,link_profile,rw_mode,cache_requested,cache_enabled_actual,
rocache,compression_requested,compression_selected,image_state,round,
disk_ts,letter_ts,ntfs_ts,auth_to_disk_ms,disk_to_letter_ms,letter_to_ntfs_ms,
recognition_ms,notes
```

字段约定：

- `server_kind`：`local` / `public`。
- `link_profile`：`L0`–`L3` / `P0`。
- `rw_mode`：`rw` / `ro`。
- `cache_enabled_actual`：以 `mounted ... cache_enabled=` 输出为准。
- `compression_selected`：服务端日志的 `selected=N`。
- `image_state`：`clean` / `dirty` / `ro`。
- 时间统一用 Unix epoch 毫秒；`*_ms` 为派生的毫秒值。

## 7. 结果表

每个单元格填 3 轮的中位数（括号内为 min–max）。`T_recognition` 单位 ms。

### 7.1 本地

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

### 7.2 公网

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

### 7.3 辅助阶段

结果表旁边附 `disk`、`disk_to_letter`、`letter_to_ntfs` 的中位数，用于判断
变化发生在盘符出现前还是 NTFS 识别阶段。

## 8. 分析问题

1. 同一链路下，开 cache 相对关 cache 的 `T_recognition` 差多少；方向是否随
   L1/L2 改变。
2. 压缩对读写盘和只读盘的收益是否一致；压缩后 cache 的读过度获取是否仍可见。
3. 只读盘 `rocache=true` 与只读旁路的差，是否仍由 32 KiB 读块过度获取解释。
4. `T_recognition` 变化主要落在 `T_disk_to_letter` 还是 `T_letter_to_ntfs`。
5. 公网 P0 与本地 L0 的差异，是否能用 RTT/吞吐基线解释。
6. 同一配置在 L0 与 L1–L3 下的排序是否稳定；是否存在方向反转。

## 9. 约束

- 读写场景每轮必须恢复同一份干净镜像；只读场景不写回。
- 每个单元格重启 `rust-cli`，避免卷缓存和会话状态跨格污染。
- 压缩切换必须重启 `storer`；不要把“客户端 `nc compress=true` 但服务端仍
  压缩关”当成压缩结果。
- 公网结果必须单列，不能和本地 tmpfs 结果直接比较绝对时间。
- 原始 watcher CSV、`.ydcap`、pcap 放 `tmp/cache-compression-matrix/`，
  不提交大文件；只提交汇总表和本文档。
