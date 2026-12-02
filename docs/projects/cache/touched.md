# touched

## 定位

`touched` 位于 `cache/src/touched/mod.rs`，是整个 cache 最左侧的纯计算层。

它只负责把“任意字节区间请求”翻译成“当前块大小下的有序逻辑块列表”。

## 组件职责

当前 `touched` 只做下面几件事：

- 校验块大小配置是否合法
- 把任意 `offset + len` 映射成有序的 `TouchedBlock` 列表
- 为每个块给出：
  - `block_index`
  - `block_base`
  - `block_offset`
  - `buffer_offset`
  - `valid_len`
- 在命中完整块数据后，按映射范围做 copy / patch

它不负责：

- resident / flush 命中裁决
- dirty 管理
- 淘汰
- flush
- 任何 right I/O

## 对外接口

| 接口 | 说明 |
| --- | --- |
| `TouchedLayout::new(block_size_bytes)` | 创建块布局 |
| `TouchedLayout::touched_blocks(offset, length)` | 计算 touched block 列表 |
| `TouchedBlock::block_range()` | 当前请求在逻辑块内的字节范围 |
| `TouchedBlock::buffer_range()` | 当前请求在调用方缓冲内的字节范围 |
| `TouchedBlock::copy_from_block(block, buffer)` | 把块内映射区间 copy 到请求缓冲区 |

## 数据链

1. `read_locked()` 或 `write_locked()` 传入任意起始偏移和任意长度。
2. `TouchedLayout::touched_blocks()` 按当前块大小切出逻辑块列表。
3. 每个 `TouchedBlock` 保存命中的块、块内偏移、缓冲偏移和有效长度。
4. 读路径可能先用 touched 列表里最低/最高缺失块组成 span 整段读；其余情况逐块处理。
5. 命中整块数据后，读用 `copy_from_block()`，写用 `buffer_range()` 合并进块数据。

## 控制链

- `Cache::read_locked()` 先调用 `touched_blocks()`。
- `Cache::write_locked()` 先调用 `touched_blocks()`。
- orchestration 通常逐个 `TouchedBlock` 做 resident / flush / remote 裁决；多块缺失时
  读路径会先尝试一次覆盖缺失块的 span 整段读。
- right I/O 不再要求块对齐；touched 的映射只服务左侧字节语义。

## 逻辑链

- 零长度请求直接返回空列表。
- 请求跨多个逻辑块时，输出顺序严格按块索引递增。
- 首块和尾块允许部分覆盖，中间块通常是整块覆盖。
- `valid_len` 表示本次请求在该块上的有效字节数，不等价于整块大小。

## 阻塞链

`touched` 没有独立阻塞链，是纯内存纯计算层：

- 不持有锁等待
- 不登记 waiter
- 不访问 right
- 不因为别的块状态阻塞

它返回错误而不是等待：

- 非法块大小
- 算术溢出
- 缓冲区长度不匹配

## 职责范围

- 只负责映射。
- 不负责缓存策略。
- 不持有块生命周期。
- 不吸收 flush / resident 语义。
