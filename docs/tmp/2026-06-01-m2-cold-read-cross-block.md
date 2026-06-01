# M2 冷读跨块

时间：`2026-06-01 20:19 +08:00` 左右  
状态：`PASS`

## 1. 目标

- 验证一次原始读跨越两个 cache block 时，远端会按块边界拆成两笔 `ReadAt`
- 验证两笔 `ReadAt.offset` 都落在各自块起点，不出现滑动窗口式非对齐补读

## 2. 操作设计

- 继续使用：

```text
block_size = 32768
```

- 选择一个明显未访问过的 2MiB 区域：

```text
base_block_0 = 2097152
base_block_1 = 2129920
offset       = 2129408
length       = 1024
```

解释：

- `2129408 = 2097152 + 32768 - 512`
- 单次 `1024B` 读会覆盖：
  - 前一块尾部 `512B`
  - 下一块头部 `512B`
- 该请求同时保持扇区对齐，适合做管理员原始盘读

## 3. 实际操作

- 本机抓包：

```powershell
pktmon filter remove
pktmon filter add yume9736 -i 192.168.86.0/24 -t TCP -p 9736
pktmon start --capture --comp 15 --pkt-size 0 --file-name C:\Users\Zightch\Desktop\driver\tmp\pktmon-m2.etl --log-mode circular
```

- Win11 管理员原始盘读：

```powershell
$dev = Get-YumePhysicalDrive
Read-RawHex -Device $dev -Offset 2129408 -Length 1024
```

## 4. 原始读结果

Win11 管理员终端 stdout：

```text
raw-read device=\\.\PhysicalDrive1 offset=2129408 length=1024 sha256=5F70BF18A086007016E948B04AED3B82103A36BEA41755B6CDDFAF10ACE3C6EF head32=0000000000000000000000000000000000000000000000000000000000000000
```

结论：

- 这次 `1024B` 原始读成功
- 当前空盘后端读回全 `00`

## 5. `pktmon` 产物

- 计数器：

```text
NIC: VMware Virtual Ethernet Adapter for VMnet1
Rx packets=30 bytes=1904
Tx packets=30 bytes=1884
```

- 导出产物：

```text
pktmon-m2.etl           49870 bytes
pktmon-m2.pcapng         5944 bytes
pktmon-m2.clean.pcapng   2744 bytes
```

- 清洗脚本输出：

```text
clean_pcap_heartbeats ... packet_blocks=60 removed=32
```

说明：

- 当前 `clean_pcap_heartbeats.py` 已按 TCP 单向流重组并回标到包块。
- 本轮 `clean.pcapng` 已先去掉纯 heartbeat 数据包，再基于清洗后的样本做协议帧重组。

## 6. 协议帧重组结果

Win11 `rw` 流重组后结果：

```text
stream 192.168.86.128:52173 -> 192.168.86.1:9736 bytes 180
  frame op=ReadAt flags=0 request_id=118 session_id=9223372036854775811 offset=2097152 length=32768
  frame op=ReadAt flags=0 request_id=119 session_id=9223372036854775811 offset=2129920 length=32768
  frame op=ConnHeartbeat flags=0 request_id=120 session_id=0
  frame op=ConnHeartbeat flags=0 request_id=121 session_id=0
  frame op=ConnHeartbeat flags=0 request_id=122 session_id=0
  frame op=ConnHeartbeat flags=0 request_id=123 session_id=0

stream 192.168.86.1:9736 -> 192.168.86.128:52173 bytes 160
  frame op=ReadAt flags=1 request_id=118 session_id=9223372036854775811
  frame op=ReadAt flags=1 request_id=119 session_id=9223372036854775811
  frame op=ConnHeartbeat flags=1 request_id=120 session_id=0
  frame op=ConnHeartbeat flags=1 request_id=121 session_id=0
  frame op=ConnHeartbeat flags=1 request_id=122 session_id=0
  frame op=ConnHeartbeat flags=1 request_id=123 session_id=0
```

关键结论：

- 这次跨块原始读触发了 `2` 次远端 `ReadAt request`
- 两次 `offset` 都是标准块起点：
  - `2097152`
  - `2129920`
- 两次 `length` 都是整块：
  - `32768`
  - `32768`
- 没有出现非对齐补读

## 7. 收口

- `M2` 通过。
- 当前证据已经满足矩阵要求：
  - 跨块请求按块边界拆成两笔远端读
  - 每笔都严格按 cache block 起点和整块长度发起

## 8. 产物

- `tmp/pktmon-m2.etl`
- `tmp/pktmon-m2.pcapng`
- `tmp/pktmon-m2.clean.pcapng`
