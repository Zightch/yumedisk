# M5 写命中不重复补块

时间：`2026-06-01 20:33 +08:00` 左右  
状态：`PASS`

## 1. 目标

- 验证同一个冷块在第一次写 miss 后，第二次同块写命中 dirty resident，不再重复触发新的远端 `ReadAt`

## 2. 操作设计

- 继续使用：

```text
block_size = 32768
scan = 30000ms
```

- 选择新的冷块：

```text
block_base = 6291456
write_a    = 6295552
write_b    = 6299648
```

- `write_a = block_base + 4096`
- `write_b = block_base + 8192`
- 两次写都在同一个 `32768B` block 内，但块内偏移不同

## 3. 实际操作

- 本机抓包：

```powershell
pktmon filter remove
pktmon filter add yume9736 -i 192.168.86.0/24 -t TCP -p 9736
pktmon start --capture --comp 15 --pkt-size 0 --file-name C:\Users\Zightch\Desktop\driver\tmp\pktmon-m5.etl --log-mode circular
```

- Win11 `rw` 侧连续原始写：

```text
write-A offset=6295552 length=512 sha256=D93EE3764E012FB8B330CCC74F1E805DC69A3567029A7435F6C01BC5EF1597B1
write-B offset=6299648 length=512 sha256=969A0FC33AEC819AFA148BDDA719F88D3281856F06014D5EDC425CD52BAFF6F5
```

结论：

- 两次原始写都被 `rw` 侧本地接受

## 4. `pktmon` 产物

- 计数器：

```text
NIC: VMware Virtual Ethernet Adapter for VMnet1
Rx packets=27 bytes=1704
Tx packets=27 bytes=1694
```

- 导出产物：

```text
pktmon-m5.etl           49922 bytes
pktmon-m5.pcapng         5356 bytes
pktmon-m5.clean.pcapng   2156 bytes
```

- 清洗脚本输出：

```text
clean_pcap_heartbeats ... packet_blocks=54 removed=32
```

## 5. 协议帧重组结果

Win11 `rw` 流重组后只剩：

```text
stream 192.168.86.128:52183->192.168.86.1:9736 bytes 38
  frame op=ReadAt flags=0 request_id=64 session_id=9223372036854775813 offset=6291456 length=32768

stream 192.168.86.1:9736->192.168.86.128:52183 bytes 28
  frame op=ReadAt flags=1 request_id=64 session_id=9223372036854775813
```

关键结论：

- 同块连续两次写的短窗口抓包里只出现了 `1` 次远端 `ReadAt`
- 该 `ReadAt` 仍然是第一次写 miss 触发的整块补读：
  - `offset=6291456`
  - `length=32768`
- 第二次同块写没有再触发新的远端 `ReadAt`
- 本次短窗口也没有看到新的远端 `WriteAt`

## 6. 收口

- `M5` 通过。
- 当前证据与目标一致：
  - 第一次写 miss 先补整块
  - 第二次同块写命中 resident dirty block
  - 不会重复做第二次远端补读

## 7. 产物

- `tmp/pktmon-m5.etl`
- `tmp/pktmon-m5.pcapng`
- `tmp/pktmon-m5.clean.pcapng`
