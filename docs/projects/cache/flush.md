# flush

## 定位

`flush` 位于 `cache/src/flush/`，是当前 cache 唯一的远端写出口。

它替换了旧 `temp` 层：不再落整块文件或整块内存副本，而是按 dirty range 排队、
合并和发送。

## 组件职责

当前 `flush` 只负责：

- 持有 pending dirty ranges（已接收、未写远端）
- 持有一批 inflight ranges（正在写远端）
- 判断提交范围是否与 inflight 重叠
- 把新提交合并进 pending，后提交覆盖先提交
- 把 pending 整批交给 send worker
- ack 后只清除本批 inflight
- 失败时把范围退回 pending，等待重试
- 为读路径提供 pending/inflight 数据 overlay 和缺口

它不负责：

- resident / `pre_write` 生命周期
- 块映射
- 远端 I/O 的实际执行（由 send worker 调 execution）
- 文件介质、临时目录或崩溃恢复

## 数据结构

```text
pending  : Vec<FlushRange>  // 按 start 升序，互不重叠且不相邻
inflight : Vec<FlushRange>  // 同一批内互不重叠
```

`FlushRange` 持有 `start` 和 `Arc<[u8]>` 数据；提交给 send worker 时只复制句柄。

pending 与 inflight 之间也不重叠：与 inflight 重叠的新提交必须先等待 inflight ack。

## 对外接口

| 接口 | 说明 |
| --- | --- |
| `submit(start, data)` | 合并进 pending；调用方保证已无 inflight 重叠 |
| `overlaps_inflight(start, end)` | 提交前检查是否需要等待 |
| `has_overlap(start, end)` | 读路径和 large read 旁路判断左侧是否有数据 |
| `block_has_data(block_base, len)` | 某块是否被 flush 覆盖 |
| `overlay_block(block_base, target)` | 把 pending/inflight 数据覆盖到块缓冲，返回远端缺口 |
| `take_batch()` | 把整批 pending 移入 inflight，返回待发送范围 |
| `ack(start, len)` | 远端写成功后清除本批 inflight 中的一段 |
| `requeue(start, len)` | 远端写失败后把这一段退回 pending |
| `is_idle()` / `covered_blocks(block_size)` | quiesce 判定和 dirty 统计 |

## 数据链

1. resident dirty victim、`pre_write` 到期、large write 旁路都构造 `(offset, data)` 范围。
2. 提交前检查 inflight 重叠；重叠则等待，直到 send worker ack。
3. 范围并入 pending；重叠的旧范围被新数据覆盖，相邻范围合并。
4. scheduler 看到 pending 非空且 inflight 为空时，整批移入 inflight 并派发 send job。
5. send worker 按范围调用 `right.write_at`。
6. ack 成功后从 inflight 删除；失败则退回 pending 等下一轮。

## 控制链

- 前台只做 `submit` 和等待 inflight 重叠解除。
- scheduler 负责批次选择，不阻塞等待；遇到 inflight 重叠就下一轮再试。
- send worker 只执行一个范围，不解释业务状态。
- 所有 inflight 完成或失败都会唤醒前台等待者和 scheduler。

## 逻辑链

- 远端写只有一个出口：flush send worker。
- 重叠范围不会同时在飞：提交阻塞 + inflight 单批。
- pending 合并保证后写覆盖先写。
- 读优先左侧：pending/inflight 覆盖的字节不读远端。
- flush ack 只清除本批范围，不影响新提交的 pending。

## 512 字节冷写

```text
写 512 字节
  -> pre_write 记录 512 字节，写调用返回成功
  -> TTL 到期：flush.submit(512 字节范围)
  -> flush 写 512 字节到远端
  -> 不读整块、不写整块
```

`DiskSession` 接受任意 offset/length，因此 flush 不需要页级 RMW。

## 职责范围

- 只负责范围排队、重叠判断、合并和远端写。
- 不持有块状态，不感知 resident / pre_write 内部结构。
- 不引入文件后端、临时目录或崩溃恢复。

相关编排与执行语义见：

- [orchestration.md](./orchestration.md)
- [worker.md](./worker.md)
- [execution.md](./execution.md)
