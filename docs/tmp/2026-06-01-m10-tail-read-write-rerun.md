# M10 尾块读写重跑

时间：`2026-06-01 21:14 +08:00` 左右  
状态：`PASS`

## 1. 说明

- 本文件只记录修复 `rm -> drop` 强制 flush 路径后的有效重跑
- 之前的失败样本保留在：
  - `docs/tmp/2026-06-01-m10-tail-read-write.md`

## 2. 本轮前提

- 已修 `NetworkMedia::drop`：
  - 不再只等自然 `dirty_scan_interval`
  - 改为主动请求 cache worker 立即推进 snapshot/flush，并在卸载前等待收口
- 本机已重新编译并替换两台 VM 的 `rust-cli.exe`

继续使用大块配置：

```text
cc fifo=1 lru=1 temp=1 block=98304 scan=30000
```

固定参数：

- `disk_size_bytes = 67108864`
- `block_size_bytes = 98304`
- 尾块起点：`67043328`
- 真实可见前缀：`65536`
- 最后 `4096B` 偏移：`67104768`

## 3. 实际执行

### 3.1 `rw` 挂载

Win11 `rust-cli`：

```text
cc fifo=1 lru=1 temp=1 block=98304 scan=30000
auth 192.168.86.1:9736 <claim_code_rw> 11
mounted target=11 ... session_id=9223372036854775818 ... raw_limit_bytes=61440
```

### 3.2 尾块冷读 + 写入

Win11 管理员原始操作：

```text
raw-read  device=\\.\PhysicalDrive1 offset=67104768 length=4096 sha256=AD7FACB2586FC6E966C004D7D1D16B024F5805FF7CB47C7A85DABD8B48892CA7
raw-write device=\\.\PhysicalDrive1 offset=67104768 length=4096 sha256=53D2E4072CC06E0F273FAC76754AC8D4957587025321F58289B994A528841851
raw-read  device=\\.\PhysicalDrive1 offset=67104768 length=4096 sha256=53D2E4072CC06E0F273FAC76754AC8D4957587025321F58289B994A528841851
```

### 3.3 `rw` 卸载

Win11 `rust-cli`：

```text
rm target=11
removed_targets=1
```

### 3.4 `ro` 新会话回读

为避免旧缓存干扰，本轮在 `rw` 卸载后才新建 `ro` 会话：

```text
Win10 rust-cli:
auth 192.168.86.1:9736 <claim_code_ro> 12
mounted target=12 ... session_id=9223372036854775819 ...
```

Win10 管理员原始读：

```text
raw-read device=\\.\PhysicalDrive1 offset=67104768 length=4096 sha256=53D2E4072CC06E0F273FAC76754AC8D4957587025321F58289B994A528841851
```

结论：

- `ro` 新挂载后已经能直接看到最终尾块新字节

## 4. 抓包结果

本机独立抓包产物：

- `tmp/pktmon-m10-pass.etl`
- `tmp/pktmon-m10-pass.pcapng`
- `tmp/pktmon-m10-pass.clean.pcapng`

清洗结果：

```text
packet_blocks=200 removed=0
```

说明：

- 这段样本里心跳仍与其他 TCP payload 共包，`clean.pcapng` 未缩小
- 后续分析仍基于 `clean.pcapng` 的 TCP 单向流重组结果

### 4.1 `rw` 尾块冷读

Win11 `rw` 流里的目标尾块补读：

```text
FRAME 14: ReadAt  req=14 session=9223372036854775818 offset=67043328 length=61440
FRAME 15: ReadAt  req=15 session=9223372036854775818 offset=67104768 length=4096
```

结论：

- 尾块冷读仍然只覆盖真实前缀
- 没有读取到真实 EOF 之后

### 4.2 `rw` 卸载 flush

同一条 Win11 `rw` 流在 `rm target=11` 后出现：

```text
FRAME 18: WriteAt req=18 session=9223372036854775818 offset=67043328 length=61440 compress=255 payload_bytes=1
FRAME 19: WriteAt req=19 session=9223372036854775818 offset=67104768 length=4096  compress=2   payload_bytes=35
```

校验：

- `67043328 + 61440 = 67104768`
- `61440 + 4096 = 65536`

结论：

- 尾块 flush 只覆盖真实可见前缀 `65536`
- 没有第三笔越过真实 EOF 的 `WriteAt`
- 前 `61440` 全零区被编码成 `compress=255`
- 最后 `4096` 模式数据被单独压缩为 `compress=2`

### 4.3 `ro` 新会话回读

Win10 新建 `ro` 会话后，对同一偏移的原始回读命中：

```text
sha256=53D2E4072CC06E0F273FAC76754AC8D4957587025321F58289B994A528841851
```

与 Win11 写入 hash 一致。

## 5. 结论

- `M10` 重跑通过
- 尾块冷读行为正确：
  - 只拉取 `61440 + 4096`
- 尾块 drop/flush 行为也已正确：
  - `rm` 前本地回读命中新字节
  - `rm` 时出现两笔连续 `WriteAt`
  - 远端写只覆盖真实前缀，不越过 EOF
  - 新 `ro` 会话原始回读命中最终字节

这次修复直接解决了上一轮 `FAIL` 里暴露的：

- 长 `scan=30000ms` 下，`rm -> drop` 未主动推进 dirty flush 的问题
