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
- 校验右侧 `read_at / write_at` 是否满足整块对齐
- 在命中完整块数据后，按映射范围做 copy / patch

它不负责：

- resident / pre_write / temp 命中裁决
- dirty 管理
- 淘汰
- flush
- 任何 temp/right I/O

## 对外接口

| 接口 | 说明 |
| --- | --- |
| `TouchedLayout::new(block_size_bytes)` | 创建块布局 |
| `TouchedLayout::touched_blocks(offset, length)` | 计算 touched block 列表 |
| `TouchedLayout::validate_right_io(offset, length)` | 校验右侧 I/O 是否按整块对齐 |
| `TouchedBlock::block_range()` | 当前请求在逻辑块内的字节范围 |
| `TouchedBlock::buffer_range()` | 当前请求在调用方缓冲内的字节范围 |
| `TouchedBlock::copy_from_block(block, buffer)` | 把块内映射区间 copy 到请求缓冲区 |

## 数据链

当前 `touched` 的数据链固定如下：

1. `read_locked()` 或 `write_locked()` 传入任意起始偏移和任意长度
2. `TouchedLayout::touched_blocks()` 按当前块大小切出逻辑块列表
3. 每个 `TouchedBlock` 保存：
   - 请求命中了哪个逻辑块
   - 这个逻辑块内的起始偏移
   - 请求缓冲区内对应的起始偏移
   - 本次在该块上的有效长度
4. 后续 orchestration 逐块处理这些 `TouchedBlock`
5. 命中整块数据后，读用 `copy_from_block()` 完成局部拷贝；写直接用 `buffer_range()` 把请求区间合并进块数据

这条链里，`touched` 产出的只是映射信息，不是块状态，也不是缓存实体。

## 控制链

当前 `touched` 的控制链固定如下：

1. `Cache::read_locked()` 先调用 `touched_blocks()`
2. `Cache::write_locked()` 先调用 `touched_blocks()`
3. orchestration 逐个 `TouchedBlock` 做后续 resident / pre_write / temp / remote 裁决
4. 右侧实际执行 I/O 前，执行层可用 `validate_right_io()` 再做一层整块校验

也就是说，`touched` 只处在请求入口和局部 copy / patch 两个位置。

## 逻辑链

当前 `touched` 的逻辑规则固定如下：

- 零长度请求直接返回空列表
- 请求跨多个逻辑块时，输出顺序严格按块索引递增
- 首块和尾块允许是部分覆盖，中间块通常是整块覆盖
- `valid_len` 表示本次请求在该块上的有效字节数，不等价于整块大小
- `validate_right_io()` 只接受：
  - `offset` 按块大小对齐
  - `length == block_size`

因此 `touched` 把左侧字节语义和右侧整块语义分开了。

## 阻塞链

`touched` 没有独立阻塞链。

它当前是纯内存纯计算层：

- 不持有锁等待
- 不登记 waiter
- 不访问 temp/right
- 不因为别的块的状态阻塞

它会返回的是错误，不是等待：

- 非法块大小
- 算术溢出
- 非法右侧对齐
- 缓冲区长度不匹配

## 职责范围

后续如果 cache 内部继续重构，`touched` 的职责范围仍应保持收紧：

- 只负责映射
- 不负责缓存策略
- 不持有块生命周期
- 不吸收 temp / resident / pre_write 语义
