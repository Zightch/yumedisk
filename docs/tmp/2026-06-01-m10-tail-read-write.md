# M10 尾块读写

时间：`2026-06-01 20:47 +08:00` 左右  
状态：`FAIL`

## 1. 目标

- 验证服务端真实介质容量不是 `cc block` 整倍数时，最后短尾块的冷读和 flush 都只覆盖真实可见前缀

本轮继续沿用 `M6` 的大块配置：

```text
cc fifo=1 lru=1 temp=1 block=98304 scan=30000
```

固定事实：

- `disk_size_bytes = 67108864`
- `block_size_bytes = 98304`
- 最后逻辑块起点：`67043328`
- 尾块真实可见前缀：`65536`
- 最后 `4096B` 偏移：`67104768`

## 2. 实际操作

### 2.1 尾块冷读

Win11 管理员原始读：

```text
raw-read device=\\.\PhysicalDrive1 offset=67104768 length=4096 sha256=AD7FACB2586FC6E966C004D7D1D16B024F5805FF7CB47C7A85DABD8B48892CA7
```

### 2.2 尾块写入

向同一偏移写入 `4096B` 模式数据 `M10-TAIL-20260601-...`：

```text
raw-write device=\\.\PhysicalDrive1 offset=67104768 length=4096 sha256=CB6D57B5DE859CBF17155FE31AF0D422236EE6D8F94243C4AD8619193533D9CC
raw-read  device=\\.\PhysicalDrive1 offset=67104768 length=4096 sha256=CB6D57B5DE859CBF17155FE31AF0D422236EE6D8F94243C4AD8619193533D9CC
```

结论：

- `rw` 本地缓存内尾块已拿到新字节

### 2.3 卸载触发 drop/flush

Win11 `rust-cli`：

```text
rm target=11
removed_targets=1
```

## 3. 抓包结果

本机抓包导出并清洗：

```text
pktmon-m10.etl
pktmon-m10.pcapng
pktmon-m10.clean.pcapng
clean_pcap_heartbeats ... packet_blocks=466 removed=136
```

对 `clean.pcapng` 做 TCP 单向流重组并解 transport frame 后，Win11 `rw` 流只看到尾块冷读：

```text
FRAME 1: ReadAt req=81 session=9223372036854775815 offset=67043328 length=61440
FRAME 2: ReadAt req=82 session=9223372036854775815 offset=67104768 length=4096
```

这说明：

- 尾块冷读路径是正确的
- 只拉取真实前缀
- 没有越过真实 EOF

但在同一轮有效抓包里，没有出现任何对应的 `WriteAt`：

```text
Win11 rw stream: no WriteAt request observed before/after rm target=11
```

## 4. `ro` 侧结果

### 4.1 不中断重读

在原有 `ro` 会话上，连续 `40s` 执行：

- `scsi_ua_probe --op tur`
- 原始读 `offset=67104768 length=4096`

结果始终为：

```text
scsi_status=0x00(GOOD), sense=none
sha256=AD7FACB2586FC6E966C004D7D1D16B024F5805FF7CB47C7A85DABD8B48892CA7
```

说明：

- 没有观察到 `CHECK_CONDITION`
- 也没有看到尾块新字节变得可见

### 4.2 `ro` 重挂载后复核

Win10 `rust-cli`：

```text
rm target=12
auth 192.168.86.1:9736 <claim_code_ro> 12
mounted target=12 ... session_id=9223372036854775817 ...
```

重挂载后再做原始读，仍然是旧零字节：

```text
raw-read device=\\.\PhysicalDrive1 offset=67104768 length=4096 sha256=AD7FACB2586FC6E966C004D7D1D16B024F5805FF7CB47C7A85DABD8B48892CA7
```

## 5. 结论

- 尾块冷读路径通过：
  - 远端读只覆盖 `61440 + 4096`
- 尾块 drop/flush 路径失败：
  - 本地 `rw` 已读回新字节
  - `rm target=11` 后没有任何远端 `WriteAt`
  - `ro` 侧长时间重读和重挂载后都仍是旧字节

当前可直接归纳为：

- `dirty_scan_interval=30000ms` 下，`rm -> drop` 没有主动把 resident dirty block 推进到 snapshot/flush
- 尾块脏数据在真正进入远端 `WriteAt` 前就被丢弃了

## 6. 后续动作

- 先修 `NetworkMedia/cache` 的卸载前强制 flush 路径
- 修完后重跑 `M10`
