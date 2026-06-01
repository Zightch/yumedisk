# M4 flush 时机

时间：`2026-06-01 20:30 +08:00` 左右  
状态：`PASS`

## 1. 目标

- 观察 `scan=30000ms` 下，`rw` 侧新字节对 `ro` 侧变得可见的最早时机
- 对照同一时间窗内抓包里的远端 `WriteAt`
- 观察 `TUR` 与真实字节可见点的对应关系

## 2. 有效版说明

- 本轮前半段曾有一次无效尝试：
  - Win10 管理员交互终端的多行脚本晚了十几秒才真正提交执行
  - 该轮时间基准被破坏，不纳入结论
- 为隔离无效尝试和前一轮残留脏块，本轮有效版先重新卸载再挂载：
  - Win11 `rm target=11`
  - Win10 `rm target=12`
  - Win11 `auth ... target=11`
  - Win10 `auth ... target=12`
- 有效版只记录这次 clean remount 后的新冷块写入与长周期观测。

## 3. 测试块与写入内容

- `block_size = 32768`
- 新冷块：

```text
block_base = 5242880
write_off  = 5246976
write_len  = 512
```

- 写入 marker：

```text
M4-FLUSH-VALID-20260601-
```

重复填满 `512B`。

## 4. 写前基线

Win10 `ro` 侧写前基线读：

```text
baseline-read offset=5246976 length=512 sha256=076A27C79E5ACE2A3D47F9DD2E83E4FF6EA8872B3C2218F66C92B89B55F36560 head32=0000000000000000000000000000000000000000000000000000000000000000
```

结论：

- 写前 `ro` 侧该偏移确认是全 `00`

## 5. 实际操作

- 本机抓包：

```powershell
pktmon filter remove
pktmon filter add yume9736 -i 192.168.86.0/24 -t TCP -p 9736
pktmon start --capture --comp 15 --pkt-size 0 --file-name C:\Users\Zightch\Desktop\driver\tmp\pktmon-m4.etl --log-mode circular
```

- Win11 `rw` 侧原始写：

```text
valid-write offset=5246976 length=512 sha256=8148573AB114795C293322D7C220CA97477B7D7065E513A1E76DCF57252D463F
```

- Win10 `ro` 侧一次性序列：
  - `t+0`
  - `t+100ms`
  - `t+500ms`
  - `t+2000ms`
  - `t+30000ms`

每个时间点都执行：

```text
TUR x1
Read-Raw 512B
```

## 6. `ro` 侧时序结果

### `t+0`

```text
probe=t+0 elapsed_ms=5
scsi_status=0x00(GOOD)
raw-read ... sha256=076A27...F36560
```

### `t+100ms`

```text
probe=t+100 elapsed_ms=174
scsi_status=0x00(GOOD)
raw-read ... sha256=076A27...F36560
```

### `t+500ms`

```text
probe=t+500 elapsed_ms=593
scsi_status=0x00(GOOD)
raw-read ... sha256=076A27...F36560
```

### `t+2000ms`

```text
probe=t+2000 elapsed_ms=2134
scsi_status=0x00(GOOD)
raw-read ... sha256=076A27...F36560
```

### `t+30000ms`

```text
probe=t+30000 elapsed_ms=30156
scsi_status=0x02(CHECK_CONDITION)
raw-read ... sha256=8148573AB114795C293322D7C220CA97477B7D7065E513A1E76DCF57252D463F
```

关键结论：

- `ro` 侧在 `0 / 100 / 500 / 2000ms` 全都还只能读到旧字节
- 到 `30156ms` 时第一次出现：
  - `TUR = CHECK_CONDITION`
  - 原始读直接变成新 marker 哈希

## 7. `pktmon` 产物

- 计数器：

```text
NIC: VMware Virtual Ethernet Adapter for VMnet1
Rx packets=121 bytes=7713
Tx packets=122 bytes=7716
```

- 导出产物：

```text
pktmon-m4.etl           59283 bytes
pktmon-m4.pcapng        23680 bytes
pktmon-m4.clean.pcapng  10480 bytes
```

- 清洗脚本输出：

```text
clean_pcap_heartbeats ... packet_blocks=243 removed=132
```

## 8. 抓包主链

Win11 `rw` 流重组后主链为：

```text
stream 192.168.86.128:52183 -> 192.168.86.1:9736 bytes 131
  frame op=ReadAt  flags=0 request_id=19 session_id=9223372036854775813 offset=5242880 length=32768
  frame op=WriteAt flags=0 request_id=26 session_id=9223372036854775813 offset=5242880 length=32768 compress=2

stream 192.168.86.1:9736 -> 192.168.86.128:52183 bytes 54
  frame op=ReadAt  flags=1 request_id=19 session_id=9223372036854775813
  frame op=WriteAt flags=1 request_id=26 session_id=9223372036854775813
```

进一步按包时间戳回标到这一条 `rw` 流，得到：

```text
ReadAt  request_id=19 rel_first=0.000s
WriteAt request_id=26 rel_first=30.031s rel_last=30.031s
```

关键结论：

- 冷写 miss 先发生整块 `ReadAt`
- 对应 dirty block 的远端 `WriteAt` 大约在抓包开始后 `30.031s` 才真正出现
- 这和 `scan=30000ms` 的预期完全对上

## 9. 收口

- `M4` 通过。
- 这一轮有效证据表明：
  - `write_locked()` 本地接受写入后，远端不会立刻写
  - `ro` 侧在前 `2s` 仍看不到新字节
  - 接近 `30s` 时，抓包出现远端 `WriteAt`
  - 同一时刻 `ro` 侧第一次收到 `CHECK_CONDITION` 并读到新字节

## 10. 产物

- `tmp/pktmon-m4.etl`
- `tmp/pktmon-m4.pcapng`
- `tmp/pktmon-m4.clean.pcapng`
