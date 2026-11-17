# 网络盘性能对比（2026-11-15）

按 [`performance-metrics.md`](performance-metrics.md) 的约定，对整理前和整理后的
tauri-client + whole storer 做同一组 16 项指标对比。

> 本文是“整理前后”的回归对比，不是能力上限。队列深度的复核见
> [`network-disk-queue-depth-2026-11-16.md`](network-disk-queue-depth-2026-11-16.md)：
> 4K Q32/Q1 的比例受会话冷启动和 AIMD 状态影响很大，这里的 Q32 数字不能直接当作稳态上限。

## 1. 环境

| 项 | 值 |
| --- | --- |
| 客户端 | vm_win11，8 逻辑核，10 GB 内存 |
| 服务端 | vm_debian，16 逻辑核，16 GB 内存 |
| 服务端模式 | whole，`ram_size = 2048` MB |
| 客户端档位 | `cache=false`，`compression=false` |
| 链路 | VMnet，未启用 tc 限速 |
| 测试工具 | DiskSpd 2.3.0 |
| 测试文件 | `Y:\diskspd-test.dat`，`-c1G` |
| 测试参数 | 4K Q1T1 `-t1 -o1 -b4K -r`；4K Q32T1 `-t1 -o32 -b4K -r`；1M Q1T1 `-t1 -o1 -b1M -s`；1M Q8T1 `-t1 -o8 -b1M -s`；统一 `-Su -c1G -d10 -W2 -L`，读 `-w0`，写 `-w100 -Z` |
| 轮次 | 每项 5 轮，取中位数 |

二进制：

| 版本 | 客户端 | 服务端 |
| --- | --- | --- |
| 整理前 | `tauri-client-p3.exe` SHA-256 `ef48dd02…00d717` | `storer-p2-linux` SHA-256 `8a44fe16…552b2d` |
| 整理后 | `tauri-client-boundary.exe` SHA-256 `7619d3d4…e8b4d8` | `storer-boundary2-linux` SHA-256 `293b4893…b66115` |

## 2. 吞吐

中位数：

| 测试项 | 版本 | Read MB/s | Read IOPS | Write MB/s | Write IOPS |
| --- | --- | ---: | ---: | ---: | ---: |
| 随机 4K Q1T1 | 整理前 | 2.66 | 680.83 | 2.35 | 601.57 |
| 随机 4K Q1T1 | 整理后 | 2.80 | 717.58 | 2.41 | 616.20 |
| 随机 4K Q32T1 | 整理前 | 2.90 | 742.01 | 2.30 | 588.37 |
| 随机 4K Q32T1 | 整理后 | 2.93 | 749.35 | 2.44 | 623.77 |
| 顺序 1M Q1T1 | 整理前 | 56.03 | 56.03 | 53.54 | 53.54 |
| 顺序 1M Q1T1 | 整理后 | 59.25 | 59.25 | 56.46 | 56.46 |
| 顺序 1M Q8T1 | 整理前 | 56.68 | 56.68 | 60.71 | 60.71 |
| 顺序 1M Q8T1 | 整理后 | 55.53 | 55.53 | 59.80 | 59.80 |

整理后相对整理前的变化：

| 测试项 | Read MB/s | Read IOPS | Write MB/s | Write IOPS |
| --- | ---: | ---: | ---: | ---: |
| 随机 4K Q1T1 | +5.3% | +5.4% | +2.6% | +2.4% |
| 随机 4K Q32T1 | +1.0% | +1.0% | +6.1% | +6.0% |
| 顺序 1M Q1T1 | +5.7% | +5.7% | +5.5% | +5.5% |
| 顺序 1M Q8T1 | −2.0% | −2.0% | −1.5% | −1.5% |

所有项落在 ±6.1% 以内，没有超过 5% 的回退项。

## 3. CPU 和内存

客户端按 3 轮统计，服务端按完整测试区间统计；CPU 峰值为 200 ms 采样中的 `% of one core`，
平均利用率为整机百分比。

| 进程 | 版本 | CPU 秒/轮 | 峰值 user | 峰值 kernel | 平均 user | 平均 kernel | 平均 total | WorkingSet 峰值 | Private 峰值 |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| tauri-client | 整理前 | 31.6 s | 43.2% | 96.7% | 0.75% | 3.18% | 3.93% | 93.4 MB | 70.3 MB |
| tauri-client | 整理后 | 32.3 s | 50.4% | 93.6% | 0.76% | 3.23% | 3.99% | 89.4 MB | 71.1 MB |
| storer | 整理前 | 45.3 s | 54.7% | 74.6% | 0.85% | 1.89% | 2.74% | 2890.5 MB | 2890.5 MB |
| storer | 整理后 | 44.7 s | 59.7% | 85.0% | 0.69% | 2.06% | 2.75% | 2872.3 MB | 2872.3 MB |

客户端 CPU 时间增加约 2%，服务端每轮下降约 1%；平均整机利用率差异在 0.06 个百分点以内，
WorkingSet 差异在 4 MB 以内。服务端峰值采样只覆盖完整一轮区间，峰值差异按采样噪声处理。

## 4. tauri-client 传输中切换压缩

同一套整理后二进制，`cache=false`，压缩初始关闭；把 175,440,000 字节文件写入网络盘，
传输过程中在磁盘编辑对话框打开压缩并保存。服务端入口限速 20 Mbit/s，tcpdump 抓
`192.168.86.128:9736`。

抓包结果：

| 阶段 | WriteAt 数量 | 压缩码 |
| --- | ---: | --- |
| 重协商前 | 1495 | 全部 raw(0) |
| SessionPause → SessionResume | 0 | — |
| 重协商后 | 1546 | 1540 个 code 6（shuffle16），6 个 code 5（delta-u32） |

- `SessionPause`、`CompactRenegotiate`、`SessionResume` 的请求和响应都成功，服务端选择版本 2。
- 暂停窗口内没有 WriteAt 帧进入发送路径。
- 传输完成后文件 SHA-256 与源文件一致：
  `196D947B901B5B6040362B62C60F9E51BA38AA83B4A73BA7AC006FB232202E6E`。
- 网络盘 target 保持 `Online`，没有掉盘。

## 5. 暂停顺序缺陷

第一轮同样的切换测试在写入压力下暴露：服务端在排空已准入数据任务之前就把 session 标记为
Paused，in-flight WriteAt 返回 `0x1204`，客户端把网络盘判为 terminal 并移除 target。

修复见 commit `38f9965`：先设置 writer pause gate，`WaitSessionIdle` 等已准入任务把响应入队，
再调用 session manager 的 `Pause`，最后回 PauseAck；gateway client handler 和 storer link
handler 都按这个顺序执行。修复后上面的抓包和哈希结果成立。
