# M3 冷写 `read-before-write`

时间：`2026-06-01 20:23 +08:00` 左右  
状态：`PASS`

## 1. 目标

- 验证对一个冷块做第一次原始写时，远端先发生一次整块 `ReadAt`
- 验证本地 cache 接受写入后，`rw` 侧立刻原始回读就能看到新字节
- 验证这时远端还不一定立刻出现 `WriteAt`

## 2. 操作设计

- 继续使用：

```text
block_size = 32768
scan = 30000ms
```

- 选择新的冷块：

```text
block_base = 3145728
write_off  = 3149824
write_len  = 512
```

- `write_off = block_base + 4096`
- 写入内容为一个 `512B` ASCII 循环模式：

```text
M3-COLD-WRITE-20260601-
```

重复填满整段 `512B`。

## 3. 实际操作

- 本机抓包：

```powershell
pktmon filter remove
pktmon filter add yume9736 -i 192.168.86.0/24 -t TCP -p 9736
pktmon start --capture --comp 15 --pkt-size 0 --file-name C:\Users\Zightch\Desktop\driver\tmp\pktmon-m3.etl --log-mode circular
```

- Win11 管理员原始写 + 原始回读：

```powershell
$dev = Get-YumePhysicalDrive
$pattern = [System.Text.Encoding]::ASCII.GetBytes('M3-COLD-WRITE-20260601-')
$bytes = [byte[]]::new(512)
for ($i = 0; $i -lt $bytes.Length; $i++) { $bytes[$i] = $pattern[$i % $pattern.Length] }
$hex = [Convert]::ToHexString($bytes)
Write-RawHex -Device $dev -Offset 3149824 -Hex $hex
Read-RawHex -Device $dev -Offset 3149824 -Length 512
```

## 4. 写入与回读结果

- 原始写：

```text
raw-write device=\\.\PhysicalDrive1 offset=3149824 length=512 sha256=3F236C79A836A530D000DFF66AD9E71D823F4938971FD68E90480D9EE4DC1965
```

- 紧接着原始回读：

```text
raw-read device=\\.\PhysicalDrive1 offset=3149824 length=512 sha256=3F236C79A836A530D000DFF66AD9E71D823F4938971FD68E90480D9EE4DC1965 head32=4D332D434F4C442D57524954452D32303236303630312D4D332D434F4C442D57
```

关键结论：

- 回读哈希与写入哈希完全一致
- `rw` 侧本地立刻可见新字节

## 5. `pktmon` 产物

- 计数器：

```text
NIC: VMware Virtual Ethernet Adapter for VMnet1
Rx packets=27 bytes=1704
Tx packets=27 bytes=1694
```

- 导出产物：

```text
pktmon-m3.etl           50046 bytes
pktmon-m3.pcapng         5356 bytes
pktmon-m3.clean.pcapng   2156 bytes
```

- 清洗脚本输出：

```text
clean_pcap_heartbeats ... packet_blocks=54 removed=32
```

## 6. 协议帧重组结果

对 `pktmon-m3.clean.pcapng` 做 TCP 方向重组后，Win11 `rw` 流只剩：

```text
stream 192.168.86.128:52173 -> 192.168.86.1:9736 bytes 38
  frame op=ReadAt flags=0 request_id=174 session_id=9223372036854775811 offset=3145728 length=32768

stream 192.168.86.1:9736 -> 192.168.86.128:52173 bytes 28
  frame op=ReadAt flags=1 request_id=174 session_id=9223372036854775811
```

关键结论：

- 冷写前确实先发生了 `1` 次整块 `ReadAt`
- 该 `ReadAt` 精确对齐到当前冷块起点：
  - `offset=3145728`
  - `length=32768`
- 在本次短窗口抓包里没有看到新的 `WriteAt`

## 7. 收口

- `M3` 通过。
- 当前证据与 cache 口径一致：
  - 写 miss 先补整块
  - 本地 cache 接受 patch 后，`rw` 侧立即能读回新字节
  - 远端 flush 仍然是后续时机，不与本次 `write_locked()` 同步

## 8. 产物

- `tmp/pktmon-m3.etl`
- `tmp/pktmon-m3.pcapng`
- `tmp/pktmon-m3.clean.pcapng`
