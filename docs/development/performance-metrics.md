# 网络盘性能测量约定

本文固定网络盘端到端性能的测量方法，用于整理前后对比和后续回归。除本文列出的指标外，不新增
“综合分”或加权分数。

本文同时是识别类指标的唯一定义处和链路参数的规范表。识别矩阵与各轮对比只引用本文，
不再各自重写指标定义或链路参数；历史文档中的数字保持原样。

## 1. 测试负载

使用 DiskSpd 实现 CrystalDiskMark 的 16 个测试项，每个测试项同时记录读和写的 MB/s 与 IOPS：

| 测试项 | Read MB/s | Read IOPS | Write MB/s | Write IOPS |
| --- | --- | --- | --- | --- |
| 随机 4K Q1T1 | 记录 | 记录 | 记录 | 记录 |
| 随机 4K Q32T1 | 记录 | 记录 | 记录 | 记录 |
| 顺序 1M Q1T1 | 记录 | 记录 | 记录 | 记录 |
| 顺序 1M Q8T1 | 记录 | 记录 | 记录 | 记录 |

固定条件：

- 使用 DiskSpd 的 `-t1/-t32`、`-o1/-o32`、`-b4K/-b1M` 组合复现 Q1T1/Q32T1 和 4K/1M；测试次数、测试文件大小和测试盘符在每次对比中保持一致，并写入报告。
- 测试对象是挂载后的网络盘卷，不在宿主机本地磁盘上跑 DiskSpd。
- 每个配置连续跑 5 轮，取 MB/s、IOPS、CPU 和内存的中位数；同时记录最小值、最大值。
- 整理前后使用同一台 vm_win11、同一台 vm_debian、同一镜像容量和同一 NTFS 格式化参数。
- 对比期间不启用 `tc` 限速；压缩和 cache 档位固定并在报告中写明。整理前后必须使用相同档位。

## 2. CPU 指标

服务端 `storer` 和客户端 `tauri-client.exe` 分开测量。

| 指标 | 定义 |
| --- | --- |
| CPU 时间 | `Process.TotalProcessorTime` 在测试开始到结束之间的增量，单位秒；同时记录 `UserProcessorTime` 增量和 `PrivilegedProcessorTime` 增量 |
| 瞬时利用率 | 200 ms 采样，单次采样内进程 CPU 时间增量除以采样间隔；分别报告应用态（user）和内核态（privileged）的 `% of one core` |
| 瞬时峰值 | 所有 200 ms 采样中应用态、内核态各自的最大值；报告时注明逻辑核数，换算成整机百分比 |
| 平均利用率 | 测试总 CPU 时间除以测试墙钟时间，再除以逻辑核数，得到整机百分比；应用态和内核态分别计算 |
| CPU 总时间 | 同一轮测试内 user + privileged 的总和，单位秒 |

时钟固定使用 `Get-Process` 的进程时间和 `Stopwatch` 墙钟时间；采样线程固定 200 ms，不随
CDM 子项重启。

## 3. 内存指标

每个进程记录：

| 指标 | 定义 |
| --- | --- |
| WorkingSet 峰值 | 测试期间 200 ms 采样中的最大 WorkingSet，单位 MB |
| Private Bytes 峰值 | 测试期间 200 ms 采样中的最大私有提交，单位 MB |
| 测试结束时 WorkingSet | 最后一轮结束后的 WorkingSet，单位 MB |

## 4. 结果表

每轮报告包含两张表：

1. **吞吐表**：4 个测试项 × 读/写 × MB/s/IOPS，共 16 个数值。
2. **资源表**：客户端和服务端分别列出 CPU 时间（总/用户/内核）、瞬时峰值（用户/内核）、
   平均利用率（用户/内核）、WorkingSet 峰值、Private Bytes 峰值。

整理前后使用同一张表并列，差异超过 5% 的项标注，并写明是提升还是回退。

## 5. 测试环境记录

每份报告至少记录：

- 日期、commit、客户端和服务端二进制 SHA-256；
- vm_win11 和 vm_debian 的逻辑核数、内存大小；
- 服务端模式（whole / gateway+storer）、`role`、`ram_size` 或镜像大小；文件后端记录 `storage_mmap`；
- 客户端 `cache` 和 `compression` 档位；
- DiskSpd 版本、线程/队列/块大小参数、测试次数、测试文件大小、测试盘符。

## 6. 识别类指标定义

以下指标用于“磁盘出现 → 文件系统识别完成并显示盘符”一类验证，最早由
`docs/validation/cache-compression-recognition-matrix-2026-11-30.md` 定义，现统一放在本文。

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

## 7. 规范链路表

同名链路在不同轮次可能代表不同参数；引用时以本表为准，并同时写出日期或改用
`L3a` / `L3b` / `L3` 的限定写法。历史文档里的数字和原始标签不回改。

| 链路 | 参数 | 启用日期与来源 | 备注 |
| --- | --- | --- | --- |
| L0 | 双向不限速 | 2026-11-30 识别矩阵 | 本地基线 |
| L1 | 仅限制 服务端→客户端 | 2026-11-30 矩阵口径为 1 Mbps；2026-12-01 链路模型口径为 L4 参数只限 S→C | 两个口径不等价，引用时必须注明轮次 |
| L2 | 仅限制 客户端→服务端 | 同 L1 | 同上 |
| L3a | 双向 1 Mbps | 2026-11-30 定义，2026-12-01 执行（识别矩阵） | 两个 flow 共享同一条 2 Mbps qdisc，单流平均约 1 Mbps |
| L3b | 双向 2 Mbps，无附加延时 | 2026-12-01（flush 统一回归、读跨度与链路模型实验） | 带宽受限对照，瓶颈是字节 |
| L3 | 双向 2 Mbps + 60 ms 单向延时 | 2026-12-01 首次使用（读跨度与链路模型实验），2026-12-02 起作为规范口径 | 小 BDP（≈30 KB）、高 RTT，瓶颈是请求数 |
| L4 | 双向 200 Mbps + 60 ms 单向延时 | 2026-12-01 | 大 BDP（≈3 MB）、高 RTT |
| P0 | 公网链路，不做 `tc` 限速 | 2026-11-30 识别矩阵 | 服务端文件后端，不能与本地 tmpfs 结果直接横比 |

使用规则：

- 裸写 `L3` 只适用于 2026-12-02 之后的“2 Mbps + 60 ms 单向”口径；更早的数据应写
  `L3a`（1 Mbps 双向）或 `L3b`（2 Mbps 双向无附加延时）。
- 方向变体（L1/L2）的基座参数在 2026-11-30 与 2026-12-01 两轮不同；只比较同一轮内的
  相对关系，不跨轮次比较绝对值。
- 2026-11-25 的首轮慢链路实验是单流 1 Mbps、无传播延时，早于 L 编号体系；它不是
  `L3a`（L3a 是两个 flow 共享 2 Mbps），引用时必须单独标注。
