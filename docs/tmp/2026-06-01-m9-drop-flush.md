# M9 drop flush

时间：`2026-06-01 21:36 +08:00` 左右  
状态：`PASS`

## 1. 目标

- 验证在小缓存 + 长扫描周期下，dirty 数据即使尚未自然 flush，`rm target=11` 也会在卸载前推进最后的远端 `WriteAt`
- 同时确认：
  - `ro` 新会话能读到最终字节
  - Win11 temp 目录被清理

本轮延续配置：

```text
cc fifo=1 lru=1 temp=1 block=32768 scan=30000
```

`rw` 会话为：

```text
session_id=9223372036854775821
```

## 2. 实际操作

选一个新的块 `G`：

- 块起点：`14811136`
- 写偏移：`14811648`

Win11 管理员原始写：

```text
raw-write device=\\.\PhysicalDrive1 offset=14811648 length=512 sha256=9040BC463B3D7D2975396450D18D67DAD78E602FA1C45ED1903F5005460A0AEB
```

随后不等 `30s` 自然扫描，Win11 `rust-cli` 直接卸载：

```text
rm target=11
removed_targets=1
```

## 3. `ro` 侧确认

Win10 新建 `ro` 会话：

```text
auth 192.168.86.1:9736 <claim_code_ro> 12
mounted target=12 ... session_id=9223372036854775822 ...
```

Win10 管理员原始回读：

```text
raw-read device=\\.\PhysicalDrive1 offset=14811648 length=512 sha256=9040BC463B3D7D2975396450D18D67DAD78E602FA1C45ED1903F5005460A0AEB
```

结论：

- `ro` 新会话看到的最终字节与 `rw` 写入 hash 一致

## 4. temp 目录

Win11 卸载后再查：

```text
%TEMP%\yumedisk-network-media\192.168.86.1_9736\zNhp0dHAozMMu9QT
```

结果：

```text
path not found
```

结论：

- 当前 `rw` cache temp 根目录已经被整体清掉

## 5. 抓包结果

本机产物：

- `tmp/pktmon-m9.etl`
- `tmp/pktmon-m9.pcapng`
- `tmp/pktmon-m9.clean.pcapng`

清洗结果：

```text
packet_blocks=200 removed=68
```

对 `clean.pcapng` 做 TCP 单向流重组后，Win11 `rw` 流里可见：

```text
FRAME 1: ReadAt  req=62 session=9223372036854775821 offset=14811136 length=32768
FRAME 2: WriteAt req=65 session=9223372036854775821 offset=14811136 length=32768 compress=2 payload_bytes=43
```

解释：

- 第一笔是冷写 `G` 的 `read-before-write`
- 第二笔就是卸载前补上的最后 `WriteAt`

Win10 `ro` 新会话流里，对目标偏移的最终读取为：

```text
FRAME 8: ReadAt req=8 session=9223372036854775822 offset=14811648 length=4096
```

对应响应 body 命中了包含 `M9-G-20260601-...` 的数据。

## 6. 结论

- `M9` 通过
- 在当前修复后的实现里，dirty block 即使没等到自然 `scan=30000ms`，`rm target=11` 也会在卸载前推进最后的远端 `WriteAt`
- 卸载后：
  - `ro` 新会话能看到最终新字节
  - Win11 temp cache 目录被清理

## 7. 本轮矩阵收口

到此，本轮 `M0` 到 `M9`、`M10` 的联调样本已经全部归档完成。
