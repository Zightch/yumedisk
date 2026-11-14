# 网络盘性能测量约定

本文固定网络盘端到端性能的测量口径，用于整理前后对比和后续回归。除本文列出的指标外，不新增
“综合分”或加权分数。

## 1. 测试负载

使用 DiskSpd 实现 CrystalDiskMark 的 4 个测试项，每个测试项同时记录读和写的 MB/s 与 IOPS：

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
- 服务端模式（whole / gateway+storer）、`role`、`ram_size` 或镜像大小；
- 客户端 `cache` 和 `compression` 档位；
- DiskSpd 版本、线程/队列/块大小参数、测试次数、测试文件大小、测试盘符。
