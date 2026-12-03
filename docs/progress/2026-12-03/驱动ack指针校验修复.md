# 驱动 ack 指针校验修复（2026-12-03）

## 现象

`d27ffcd6`（第二轮审计）构建的驱动在 `vm_win11` 上挂载网络盘后：

- 磁盘能出现（2 GiB、MBR），但分区枚举不出来，没有盘符；
- 直接读 `\\.\PhysicalDriveN` 的 LBA 0 返回 I/O 错误；
- System 日志 3 分钟内约 600 条 `disk` 事件 153（LBA 0 重试）；
- 同一驱动下本地 `mem` 盘读写正常。

对照：12/02 的驱动包（`oem23` / `oem24`，含第一轮审计、不含第二轮）配同一客户端、
同一服务端、同一镜像，LBA 0 能读出 MBR，分区和盘符正常，16 MiB 写入回读
SHA-256 一致。旧客户端配 `d27ffcd6` 驱动同样失败，因此不是客户端或服务端的回归。

## 根因

第二轮给 ack 路径加了“用户缓冲校验”，但用错了地址空间：

- KMDF 的 slot proxy 通过 `WdfRequestRetrieveOutputBuffer` 取 METHOD_OUT_DIRECT
  输出缓冲，得到的是内核地址；`transport/slot/slot.c` 把它写进
  `batch->KernelVa`（`KernelVa` / `SourceVa` / `MediaVa` 同源）。
- `queue/read/read.c` 的 `DiskApplyReadAck` 和 `queue/write/ack/settle.c` 的
  `DiskSettleWriteAckRange` 对这些字段无条件调用 `ProbeForRead` / `ProbeForWrite`。
- `ProbeFor*` 只接受用户范围，内核地址直接抛异常，被转成
  `STATUS_INVALID_USER_BUFFER`；所有读 / 写 ack 被拒，系统侧只能反复重试。

为什么第二轮没有发现：

- `Layer2SlotProbe` 直接对 miniport 提交用户态缓冲，`KernelVa` 确实是用户 VA，
  Probe 能通过；
- 本地 denseMem 盘走 `MediaBase` 映射的直接读写，不经过 batch ack，所以本地盘正常；
- 只有 `AppKernel -> YumeDiskKMDF -> YumeDiskSCSI` 的产品路径会踩到。

## 修复

- 删除 `core/protocol.c` / `core/protocol.h` 的 `DiskProbeUserRange`；
- 删除 `queue/read/read.c` 和 `queue/write/ack/settle.c` 里的 Probe 调用与
  `probeStatus` 分支；
- 保留非零、长度上限、事件 / seq 范围校验；实际拷贝继续由 `__try/__except`
  兜底，失效地址返回 `STATUS_INVALID_USER_BUFFER`，不会 bugcheck；
- 同步修正 `core/protocol.h` 和相关注释里“host pointers are user-mode”的错误描述。

共 4 个文件，+14 / −90 行。

## 验证

修复版驱动（`oem25` / `oem26`，0.1.2.1）在 `vm_win11` 上：

- 2 GiB NTFS 镜像挂载后出现分区和盘符，直接读 LBA 0 返回 MBR；
- 64 MiB 文件写入后读回，SHA-256 一致；
- 512 MiB 顺序写（`FileStream.Flush(true)`）成功；
- 没有再出现 `disk` 事件 153。

性能对比：12/02 驱动包（含第一轮、不含第二轮）对修复后的 HEAD，同一台
`vm_win11` / `vm_debian`、同一 HEAD 服务端、同一镜像，L0 不做 `tc` 限速。

识别时间（10 轮中位，ms）：

| 项 | 12/02 | 修复版 | 差 |
| --- | ---: | ---: | ---: |
| C1 读写盘 cache | 156.0 | 158.5 | +1.6% |
| C3 读写盘直通 | 171.5 | 173.0 | +0.9% |
| C5 只读盘 cache | 105.5 | 110.5 | +4.7% |
| C7 只读盘直通 | 102.0 | 107.0 | +4.9% |

512 MiB 顺序写（2 轮，含刷盘）：

| 配置 | 12/02 | 修复版 |
| --- | ---: | ---: |
| cache | 162.5 / 175.6 MiB/s | 249.8 / 250.2 MiB/s |
| direct | 123.6 / 101.2 MiB/s | 102.9 / 124.2 MiB/s |

512 MiB 裸设备顺序读（direct，绕过文件系统缓存）：91.3 → 105.4 MiB/s。

结论：识别在 ±5% 噪声内，直通写持平，cache 写约 +48%，裸读约 +15%，没有性能回退。

## 规则更新

- [`protocols/driver-app/io-lifecycle.md`](../../protocols/driver-app/io-lifecycle.md#ack-中的宿主指针)：
  明确 ack 指针的地址空间由传输路径决定；SCSI 不做 `ProbeFor*`，只做数值 / 范围
  校验和 `__try` 拷贝；用户范围校验只能由知道缓冲来源的端点完成。
- [`projects/driver/testing.md`](../../projects/driver/testing.md#产品数据路径回归)：
  ack / slot / 缓冲所有权改动必须回归产品路径，不能只跑 `Layer2SlotProbe`；最小项是
  vm_win11 上挂网络盘、读 LBA 0、写不小于 64 MiB 文件并回读校验。
- [`projects/driver/README.md`](../../projects/driver/README.md)：把“KMDF proxy 填内核
  VA、直连端点填用户 VA、SCSI 不做 `ProbeFor*`”列为长期实现规则。

以后增加指针或缓冲校验时先确认该字段由哪个端点填写：被 KMDF proxy 替换过的字段不能
按用户地址校验；只在一个端点验证通过不算完成。

## 遗留

- `rust-cli` 的 `rm target=0` 后重新挂载，读文件数据会卡住；用 12/02 驱动加旧客户端
  也能复现，不是本次修复或第二轮审计引入。`rm` 是冷拔语义，产品 eject 路径明确丢弃
  未同步的 cache（`backend/disk_service/mount.rs` 的注释）；更像冷拔未清理 Windows
  卷状态。需要后续用 Explorer 安全弹出 / 干净卸载路径单独验证。
- 文件级顺序读受 Windows 文件缓存影响很大（旧客户端读到 500–800 MiB/s，修复版回落到
  网络速度），本轮的读吞吐结论采用绕过文件缓存的裸设备读。
