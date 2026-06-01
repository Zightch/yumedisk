# M6 大块跨 `60KiB`

时间：`2026-06-01 20:38 +08:00` 左右  
状态：`PASS`

## 1. 目标

- 在 `cc block=98304` 下，验证单个 cache block 的右侧补读会按协议 `raw_limit_bytes=61440` 自动拆成两笔

## 2. 本轮配置

- Win11 `rust-cli`

```text
rm target=11
cc fifo=1 lru=1 temp=1 block=98304 scan=30000
auth 192.168.86.1:9736 <claim_code_rw> 11
ls
```

- Win10 `rust-cli`

```text
rm target=12
auth 192.168.86.1:9736 <claim_code_ro> 12
ls
```

- 挂载结果

```text
Win11: mounted target=11 ... session_id=9223372036854775815 ... raw_limit_bytes=61440
Win10: mounted target=12 ... session_id=9223372036854775816 ... raw_limit_bytes=61440
```

## 3. 抓包

本机重新开启独立抓包段：

```powershell
pktmon filter remove
pktmon filter add yume9736 -i 192.168.86.0/24 -t TCP -p 9736
pktmon start --capture --comp 15 --pkt-size 0 --file-name C:\Users\Zightch\Desktop\driver\tmp\pktmon-m6.etl --log-mode circular
```

结束后导出并清洗：

```powershell
pktmon stop
pktmon etl2pcap ...\pktmon-m6.etl --out ...\pktmon-m6.pcapng
python tools\clean_pcap_heartbeats.py --input ...\pktmon-m6.pcapng --output ...\pktmon-m6.clean.pcapng
```

清洗结果：

```text
packet_blocks=216 removed=0
```

说明：

- 这段短样本里心跳仍与其他 TCP payload 共包，当前清洗脚本没有改写 mixed packet，因此 `clean.pcapng` 大小未变
- 后续分析仍基于 `clean.pcapng` 的 TCP 单向流重组结果，只关注 `ReadAt / WriteAt`

## 4. 实际操作

- 选取此前未触碰过的 `98304B` 逻辑块
- 逻辑块起点：`9830400`
- 在该块内做一次冷读：

```text
offset=9834496
length=512
```

- Win11 管理员原始读：

```text
raw-read device=\\.\PhysicalDrive1 offset=9834496 length=512 sha256=076A27C79E5ACE2A3D47F9DD2E83E4FF6EA8872B3C2218F66C92B89B55F36560
```

## 5. 协议观测

对 `pktmon-m6.clean.pcapng` 做 TCP 单向流重组并按 `2B length + payload` transport frame 解帧后，Win11 `rw` 流里可见：

```text
FRAME 13: ReadAt req=13 session=9223372036854775815 offset=9830400 length=61440
FRAME 14: ReadAt req=14 session=9223372036854775815 offset=9891840 length=36864
```

校验：

- `9830400 + 61440 = 9891840`
- `61440 + 36864 = 98304`

结论：

- 单个 `98304B` cache block 的补读确实被拆成两笔连续且不重叠的右侧 `ReadAt`
- 拆分长度正好是：
  - `61440`
  - `36864`
- 与最新 `docs/network` 中“单次 data-plane raw 最大 `60KiB`，大块 I/O 由 client 在协议外主动拆片”的定义一致

补充说明：

- 抓包中 `FRAME 5/6` 还出现过一次 `offset=0` 的 `61440 + 36864`，属于挂载后的系统探测流量，不是本次指定偏移的测试读
- 本轮判定只看 `FRAME 13/14`

## 6. 产物

- `tmp/pktmon-m6.etl`
- `tmp/pktmon-m6.pcapng`
- `tmp/pktmon-m6.clean.pcapng`
