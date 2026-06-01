# M1 冷读单块

时间：`2026-06-01 20:17 +08:00` 左右  
状态：`PASS`

## 1. 目标

- 验证 `rw + cache` 侧对一个未访问过的块做第一次原始读时，只触发一次按块对齐的远端 `ReadAt`
- 紧接着对同一偏移再读一次，不再触发新的远端 `ReadAt`

## 2. 前置状态

- 延续 `M0` 有效重跑后的挂载态：
  - Win11 `target=11`, `read_only=false`
  - Win10 `target=12`, `read_only=true`
- Win11 cache 默认参数保持：

```text
fifo=1 lru=1 temp=1 block=32768 scan=30000
```

## 3. 无效采样说明

- 首次尝试使用了 `offset=4096 length=512`。
- 抓包里只有 heartbeat，没有新的 `ReadAt`。
- 这说明低位块很可能已经被挂载后的系统探测提前碰过，不满足“冷块”前提。
- 本轮有效采样改用：

```text
offset=1048576
length=512
```

- `1048576` 恰好是 `32768 * 32`，同时明显远离系统常见探测区。

## 4. 实际操作

- 本机抓包：

```powershell
pktmon filter remove
pktmon filter add yume9736 -i 192.168.86.0/24 -t TCP -p 9736
pktmon start --capture --comp 15 --pkt-size 0 --file-name C:\Users\Zightch\Desktop\driver\tmp\pktmon-m1.etl --log-mode circular
```

- Win11 管理员原始盘读两次：

```powershell
$dev = Get-YumePhysicalDrive
Read-RawHex -Device $dev -Offset 1048576 -Length 512
Read-RawHex -Device $dev -Offset 1048576 -Length 512
```

## 5. 原始读结果

Win11 管理员终端两次输出完全一致：

```text
raw-read device=\\.\PhysicalDrive1 offset=1048576 length=512 sha256=076A27C79E5ACE2A3D47F9DD2E83E4FF6EA8872B3C2218F66C92B89B55F36560 head32=0000000000000000000000000000000000000000000000000000000000000000
raw-read device=\\.\PhysicalDrive1 offset=1048576 length=512 sha256=076A27C79E5ACE2A3D47F9DD2E83E4FF6EA8872B3C2218F66C92B89B55F36560 head32=0000000000000000000000000000000000000000000000000000000000000000
```

结论：

- 两次用户侧可见字节一致
- 当前后端仍为空盘，读到全 `00`，符合预期

## 6. `pktmon` 产物

- 计数器：

```text
NIC: VMware Virtual Ethernet Adapter for VMnet1
Rx packets=27 bytes=1704
Tx packets=27 bytes=1694
```

- 导出产物：

```text
pktmon-m1.etl           49346 bytes
pktmon-m1.pcapng         5356 bytes
pktmon-m1.clean.pcapng   2156 bytes
```

- 清洗脚本输出：

```text
clean_pcap_heartbeats ... packet_blocks=54 removed=32
```

说明：

- 当前 `clean_pcap_heartbeats.py` 已按 TCP 单向流重组并回标到包块。
- 本轮 `clean.pcapng` 已有效删掉纯 heartbeat 数据包，再基于清洗后的样本做协议帧重组。

## 7. 协议帧重组结果

对 `pktmon-m1.clean.pcapng` 做 TCP 单向字节流重组后，Win11 `rw` 流得到：

```text
stream 192.168.86.128:52173 -> 192.168.86.1:9736 bytes 142
  frame op=ReadAt flags=0 request_id=91 session_id=9223372036854775811 offset=1048576 length=32768
  frame op=ConnHeartbeat flags=0 request_id=92 session_id=0
  frame op=ConnHeartbeat flags=0 request_id=93 session_id=0
  frame op=ConnHeartbeat flags=0 request_id=94 session_id=0
  frame op=ConnHeartbeat flags=0 request_id=95 session_id=0

stream 192.168.86.1:9736 -> 192.168.86.128:52173 bytes 132
  frame op=ReadAt flags=1 request_id=91 session_id=9223372036854775811
  frame op=ConnHeartbeat flags=1 request_id=92 session_id=0
  frame op=ConnHeartbeat flags=1 request_id=93 session_id=0
  frame op=ConnHeartbeat flags=1 request_id=94 session_id=0
  frame op=ConnHeartbeat flags=1 request_id=95 session_id=0
```

关键结论：

- 只看到 `1` 次 `ReadAt request`
- 该请求为块对齐：
  - `offset=1048576`
  - `length=32768`
- 只看到与它对应的 `1` 次 `ReadAt response`
- 第二次同偏移 `512B` 原始读没有再触发新的远端 `ReadAt`

## 8. 收口

- `M1` 通过。
- 当前证据已经满足矩阵要求：
  - 第一次读触发一次整块远端补读
  - 第二次同块读命中本地 cache
  - 远端没有出现第二次 `ReadAt`

## 9. 产物

- `tmp/pktmon-m1.etl`
- `tmp/pktmon-m1.pcapng`
- `tmp/pktmon-m1.clean.pcapng`
