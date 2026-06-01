# M8 rehydrate

时间：`2026-06-01 21:28 +08:00` 左右  
状态：`PASS`

## 1. 说明

- 为避免 `M7` 归档时间跨过 `scan=30000ms` 的自然 flush 窗口，本轮在同一小缓存配置下立即重建一个新的 `D/E/F` spill 前置状态
- 目标是捕捉“被 spill 的 dirty block 再次访问”时，线上三机环境真实发生的收束路径

固定配置：

```text
cc fifo=1 lru=1 temp=1 block=32768 scan=30000
```

Win11 `rw` 会话：

```text
mounted target=11 ... session_id=9223372036854775821 ...
```

## 2. 前置状态重建

选取三块新的连续块：

- `D`
  - 块起点 `14680064`
  - 写偏移 `14680576`
- `E`
  - 块起点 `14712832`
  - 写偏移 `14713344`
- `F`
  - 块起点 `14745600`
  - 写偏移 `14746112`

Win11 管理员连续写入：

```text
raw-write offset=14680576 length=512 sha256=DB1B7B8749221BB9EF5EBE6D32436C5D6B2B1F0547189610F20650746BB37B4B
raw-write offset=14713344 length=512 sha256=714D5B957041D79330088F93994F98CF4358CBF5FD61475895B57C95AC60C020
raw-write offset=14746112 length=512 sha256=8BBA91CC67131D6B1CDA5BEB50DB76CCBAC48BBF465384E6978C0F732BD4BEC3
```

此时 temp 目录里出现：

```text
block-448.temp  32768
```

结论：

- `D` 已先被 spill 到 temp

## 3. 实际观测

在 spill 建立后立即开启一段独立抓包，只覆盖对 `D` 的回读窗口。

Win11 管理员原始回读：

```text
raw-read device=\\.\PhysicalDrive1 offset=14680576 length=512 sha256=DB1B7B8749221BB9EF5EBE6D32436C5D6B2B1F0547189610F20650746BB37B4B
```

结论：

- 回读命中的是最新 `D` 字节
- 没有回退到旧远端内容

回读后再看 temp 目录，已经为空。

## 4. 抓包结果

本机产物：

- `tmp/pktmon-m8-rerun.etl`
- `tmp/pktmon-m8-rerun.pcapng`
- `tmp/pktmon-m8-rerun.clean.pcapng`

清洗结果：

```text
packet_blocks=60 removed=20
```

对 `clean.pcapng` 做 TCP 单向流重组后，Win11 `rw` 流里出现：

```text
FRAME 1: WriteAt req=33 session=9223372036854775821 offset=14680064 length=32768 compress=2 payload_bytes=43
FRAME 2: ReadAt  req=34 session=9223372036854775821 offset=14745600 length=32768
FRAME 3: WriteAt req=35 session=9223372036854775821 offset=14712832 length=32768 compress=2 payload_bytes=43
FRAME 4: ReadAt  req=36 session=9223372036854775821 offset=14680064 length=32768
FRAME 5: WriteAt req=37 session=9223372036854775821 offset=14745600 length=32768 compress=2 payload_bytes=43
```

## 5. 解释

本轮线上真实行为不是“直接从 temp 里把 `D` 塞回 resident 且完全不碰远端”，而是：

1. 访问 spilled `D`
2. 先推进 dirty block 的远端 flush
3. 再对 `D` 发起块级 `ReadAt`
4. 最终本地回读仍拿到最新 `D` 字节

从结果看，这条路径满足 `M8` 的核心要求：

- 不会把旧远端字节回退覆盖到最新脏数据
- temp 状态在本次访问后收束掉了

## 6. 结论

- `M8` 通过
- 三机联调下，访问 spilled dirty block 的真实链路更接近：
  - `flush dirty chain -> read latest block back`
- 关键正确性已经满足：
  - `D` 最终读回的是最新写入内容
  - temp 文件在本次访问后被清掉
  - 没有出现旧字节回退

## 7. 后续

- 进入 `M9`
- 在当前小缓存配置下重新制造一个尚未自然 flush 的 dirty block，然后直接 `rm target=11`，验证卸载前最后的远端 `WriteAt`
