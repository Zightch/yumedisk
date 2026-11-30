# Cache 增量改造 TODO

> 状态：已实现并验证（2026-11-30）。下文“当前现状”保留改造前记录。

## 目标要求

cache 整体逻辑不变，只改七处：

1. 块大小 `32 KiB → 4 KiB`，FIFO/LRU/temp/pre-write 容量按块数 ×8。
2. 连续读触发 32/64 KiB readahead。
3. 超过阈值的 large read 直接走 `AtIo`，不进入缓存。
4. 超过阈值的 large write 跳过 resident/pre-write，直接提交 flush。
5. temp 层重写成 flush 层，增加范围重叠检查和阻塞，向网络层推送时合并范围。
6. flush（原 temp）删除文件/内存介质选择，统一使用内存，删除文件暂存接口。
7. pre-write TTL 到期后不再整块拉取覆盖再写回，直接把 dirty range 提交给 flush。

large I/O 阈值：

```text
large_read_bypass_bytes  = 64 * 1024
large_write_bypass_bytes = 64 * 1024
```

- `large_read_bypass_bytes`：`length >= 阈值` 且没有 dirty/pending/inflight
  覆盖时，直接 `AtIo.read_at`；不查 resident、不插入、不淘汰。
- `large_write_bypass_bytes`：`length >= 阈值` 且没有 resident/pre-write 覆盖时，
  跳过 resident/pre-write，直接提交 flush；不进入块缓存。
- 阈值通过 `cc bigread=<bytes>` / `cc bigwrite=<bytes>` 调整；`0` 表示关闭。

本轮保留简单阈值绕过，不引入 streaming 页或独立准入队列：

- 图片预览实测是一次性大读，块复用约 5.7%，阈值旁路直接避免 LRU 污染；
- streaming 页需要额外状态、淘汰顺序和并发窗口，收益要等 32–63 KiB 顺序读
  或“部分命中大读”出现后再判断；
- 先记录 bypass 读/写字节和 cache 命中率，用数据决定是否升级。

以下行为保持不变：

- resident / pre-write 的块状态、命中、等待和淘汰逻辑。
- 读路径仍然先用 resident、pre-write 数据覆盖请求范围，再决定是否读远端。
- 写调用仍然先进入 resident 或 pre-write，返回本地接收成功。
- flush 左侧的数据是系统最近修改/读取的数据；读不绕过左侧直接读远端旧值。

前置条件：[传输层 TODO](./todo-transport-frame-u32.md) 完成 64 KiB 业务上限。
网络层 `DiskSession::read_at/write_at` 本身已经支持任意 offset/length；当前
要求整块对齐的是 host-media 的 cache 适配器 `DiskSessionAtIo`，这是旧 cache
实现自己加的约束，不是传输协议约束。

## 当前现状

- `CacheConfig.block_size_bytes` 默认 32 KiB；FIFO/LRU/temp/pre-write 按 32 KiB
  块计数。
- 读 miss 一次拉整个 32 KiB 块。
- 冷写 512 字节先进入 pre-write，不读远端；TTL 到期时
  `materialize_pre_write_block` 读回 32 KiB、覆盖 512、写 32 KiB temp，flush
  再写 32 KiB。
- 32 KiB 块模型下所有远端 I/O 都是整块对齐，temp 的块状态保证同一块不会出现
  两个重叠范围在飞。
- 2026-11-30 实测：
  - 文件系统识别的 4 KiB 读仍会拉 32 KiB 块。
  - 图片预览 cache=true 4.06 s，cache=false 2.98 s；cache=true 系统读 61.4 MB，
    5.7% 块复用。
  - 全局 4 KiB 块对照 16.85 s，15,007 笔 4 KiB `ReadAt`，说明需要 readahead。

## 工作内容

1. 把默认块大小改为 4 KiB，容量按块数 ×8。
2. 在读 miss 路径加入连续读检测和 32/64 KiB readahead。
3. 增加 large read 旁路：
   - `length >= large_read_bypass_bytes` 且没有 dirty/pending/inflight 覆盖时，
     直接 `AtIo.read_at`；
   - 不进入 resident，不触发 readahead，不改变 cache 容量；
   - 与 pre-write、flush pending/inflight 重叠时回 cache 路径，保证读到最新数据。
4. 增加 large write 旁路：
   - `length >= large_write_bypass_bytes` 且没有 resident/pre-write 覆盖时，
     跳过 resident/pre-write，直接 `flush.submit`；
   - flush 仍负责范围合并、重叠阻塞和 AtIo 写出；
   - 与 resident/pre-write 重叠时回普通 cache 写路径，避免留下旧 clean 页。
5. 把 temp 层替换为 flush 层：
   - dirty range 排队；
   - 提交范围与 inflight 重叠时阻塞；
   - 推送网络前合并连续/重叠范围。
6. 删除 flush 的介质选择：
   - 删除 `TempBackendKind`、`temp_backend`、`temp_dir` 等文件/内存选择；
   - flush pending 统一保存在内存；
   - 删除文件 temp 后端、文件临时目录准备和对应配置；
   - 删除 `cc`/`NetworkCacheDefaults` 中的 temp backend 字段。
7. 改 pre-write TTL：直接提交 dirty range 给 flush，不做整块物化。
8. 更新 diagnostics、测试和文档。
9. 删除旧 temp 整块回写和 pre-write 整块物化路径。

## 实现细节

### 1. 4 KiB 块与容量

```text
DEFAULT_BLOCK_BYTES = 4096
fifo_blocks = 1536 * 8 = 12288
lru_blocks  = 768 * 8  = 6144
temp_blocks = 384 * 8  = 3072
pre_write_blocks = 768 * 8 = 6144
```

`block_size_bytes` 保留原名，默认改为 4096。resident / pre-write 的块状态逻辑不变，
只是块变小、块数变多。

`DiskSessionAtIo` 是 host-media 的 cache 适配器，不是网络协议层：

- 当前 `validate_request` 要求 `offset % block_size == 0 && length == block_size`；
- 这个约束只服务旧 cache 的整块 I/O；
- 改成范围写回后删除该检查，只保留范围边界校验；
- 网络层 `DiskSession` 不需要改，它已经按请求长度拆成
  `MAX_DATA_PLANE_RAW_BYTES` 分片。

### 2. 连续读 readahead

- 保持现有单块读路径：miss 时按 `TouchedLayout` 定位 4 KiB 块。
- 当 miss 的块与前一个 miss/命中块连续时，触发 readahead：
  - 默认 `readahead_bytes = 32 KiB`；
  - 最大 `64 KiB`；
  - 不跨过 `MAX_DATA_PLANE_RAW_BYTES`。
- readahead 通过一次 `AtIo.read_at` 拉取连续范围，把结果填入多个 resident 块。
- 单块随机读不触发 readahead。
- 4 KiB stride 32 KiB 的读不触发大范围预取。

### 3. Large read 旁路

在读入口、进入 resident 之前判断：

```text
if large_read_bypass_bytes > 0
   and length >= large_read_bypass_bytes
   and range 不与 pre-write dirty / flush pending / flush inflight 重叠:
       AtIo.read_at(offset, buffer)
       return
```

- 不查 resident，不插入 resident，不触发 readahead，不淘汰任何块。
- 大块读不改变系统请求范围；一次 `AtIo.read_at` 读完整请求，由传输层按
  64 KiB 上限拆帧。
- large read 旁路不插入 resident、不触发 readahead、不淘汰 resident；不会让
  cache 因为返回快而把后续系统读扩成整文件读取。
- 与 pre-write、flush pending/inflight 重叠时，整笔回 cache 路径，避免读到
  远端旧值。不做“部分 direct、部分 cache”的混合拼接，减少状态组合。
- 阈值只作用于可写、已启用 cache 的网络盘；cache=false 本来就走 Direct。
- `cc bigread=<bytes>` 修改阈值；`0` 关闭旁路；默认 64 KiB。

### 4. Large write 旁路

写入口、进入 resident/pre-write 之前判断：

```text
if large_write_bypass_bytes > 0
   and length >= large_write_bypass_bytes
   and range 不与 resident / pre-write 重叠:
       flush.submit(offset, data)
       return
```

- 跳过 resident 和 pre-write，不产生块状态，不做 RMW。
- 不直接调用 `AtIo.write_at`，而是提交给 flush：
  - flush 仍负责 pending/inflight 重叠检查和范围合并；
  - 所有远端写仍只有一个出口，保持单一写序。
- 与 resident/pre-write 重叠时回普通 cache 写路径；避免留下旧 clean 页，也避免
  pre-write 与直写交叉。
- 与 flush pending/inflight 重叠时不需要回退；flush 自己会合并或阻塞。
- `flush.submit` 返回后数据归 flush 所有，写调用返回成功；读从 flush pending
  拿到新数据。若以后要求大写到远端 ack 才返回，再加 `submit_and_wait`，不改
  普通写语义。
- 大写入不触发任何 resident 插入或淘汰。

### 5. Flush 层

介质固定为内存：

- 不保留 `TempBackendKind::File`、`temp_backend` 或 `temp_dir`；
- flush pending 直接持有 `Vec<u8>`；
- 删除文件 temp 后端、临时目录准备和 `prepare_cache_temp_dir` 依赖；
- `CacheConfig`、`NetworkCacheDefaults`、`cc` 中不再出现 temp backend 选项。

数据结构：

```text
pending  : 已接收、未写远端的 dirty ranges，范围互不重叠
inflight : 正在写远端的 ranges，同一时刻一批，范围互不重叠
```

`submit(range)`：

```text
lock flush
while range overlaps inflight:
    wait
merge range into pending
    覆盖 pending 中重叠的旧范围
unlock
```

`flush worker`：

```text
lock flush
取一批互不重叠的 pending range
合并连续/相邻范围
移到 inflight
unlock
按 offset 顺序 write_at 实际范围
lock flush
ack 后只清除本批 inflight
失败保留数据并上报
unlock
```

规则：

- 所有远端写只由 flush worker 发起。
- 与 inflight 重叠的提交必须阻塞；远端不会同时收到两个重叠范围。
- pending 内的重叠由后提交覆盖先提交。
- 推送网络时合并连续范围，单次不超过传输层允许的最大 payload。

### 6. 读路径

读入口先判断 large read 旁路：

```text
length >= large_read_bypass_bytes 且无 dirty/pending/inflight 重叠
    -> 直接 AtIo.read_at，不进入下面的 cache 路径
```

其余请求走现有 cache 路径：

```text
resident -> pre-write -> flush pending/inflight -> 远端
```

- resident / pre-write 命中时仍直接用其数据覆盖请求。
- 原 temp 命中位置由 flush pending/inflight 承接。
- 只有未被左侧覆盖的字节才读远端。
- 与 inflight 重叠的读直接用 inflight 数据，不读远端旧值。
- 部分命中 pending、部分需要远端时按范围拼接。
- readahead 只用于 `length < large_read_bypass_bytes` 的连续读；large read
  本身已经是一次完整的 `AtIo` 请求，不再预取。

### 7. pre-write TTL

- pre-write 的合并、容量、等待逻辑不变。
- TTL 到期时取 covered ranges 和对应数据，调用 `flush.submit`。
- 不读整块、不覆盖、不写 temp。
- 提交阻塞时 pre-write 条目保留，读仍可从 pre-write 取数据。
- 提交成功后 pre-write 条目释放，读由 flush pending/inflight 提供同一数据。

### 8. 一致性

- 远端写只有一个出口：flush worker。
- large write 只跳过 resident/pre-write，最终仍由 flush.submit 进入同一队列，
  不产生第二个远端写出口。
- 重叠范围不会同时在飞：`submit` 阻塞 + inflight 单批。
- pending 合并保证后写覆盖先写。
- 读优先左侧，inflight 数据直接返回，不读远端。
- flush ack 只清除本批 inflight，不删除新提交的 pending。

### 9. 512 字节冷写

```text
写 512 字节
  -> pre-write 记录 512 字节，写调用返回成功
  -> TTL 到期：flush.submit(512 字节范围)
  -> flush 写 512 字节到远端
  -> 不再读 32 KiB、不再写 32 KiB
```

网络层 `DiskSession` 本身接受任意 offset/length；删除 `DiskSessionAtIo` 的整块
校验后，flush 可以直接提交 `offset=page_base+512, length=512`，不需要读回
4 KiB 页。只有未来主动限制 `WriteAt.offset` 对齐时，才需要退回页级 RMW。

### 10. 删除清单

- temp 整块存储和 `flush_active_temp` 整块回写。
- `materialize_pre_write_block` 的整块读和覆盖。
- `drain_pre_write_to_temp` 的整块物化。
- 旧 32 KiB 默认值和旧容量默认值。
- 旧块语义测试、diagnostics 字段和文档描述。

## 测试工作

1. 4 KiB 块：
   - 默认块大小、容量 ×8；
   - 单块读写、跨块读写、尾块。
2. readahead：
   - 连续 4 KiB 读触发 32 KiB 预取；
   - 单块随机读不触发；
   - 4 KiB stride 32 KiB 不触发；
   - 预取范围不超过 64 KiB 和传输层上限。
3. large read 旁路：
   - 64 KiB 读直接 `AtIo`，不插入 resident、不触发淘汰；
   - 32 KiB 读仍进入 cache/readahead；
   - 与 pre-write dirty 重叠时回 cache 路径；
   - 与 flush inflight 重叠时不读远端旧值；
   - `cc bigread=0` 关闭旁路，全部走 cache；
   - 连续 large read 不改变 cache 命中率和 LRU 内容。
4. large write 旁路：
   - 64 KiB 写跳过 resident/pre-write，直接进入 flush pending；
   - 不产生 pre-write 条目、不产生 RMW；
   - 与 resident/pre-write 重叠时回普通 cache 写路径；
   - 与 flush pending/inflight 重叠时由 flush 合并或阻塞；
   - `cc bigwrite=0` 关闭旁路，全部走普通 cache 写；
   - 写返回后立刻读，读到 flush pending 中的新数据。
5. flush：
   - 512 字节提交只写 512 字节；
   - 两笔不重叠范围合并；
   - 两笔重叠范围，后一笔在 inflight 完成前阻塞；
   - 后提交覆盖 pending 中的旧范围；
   - ack 只清除本批范围。
6. 读一致性：
   - 写返回后立刻读，读到新数据；
   - inflight 范围读不访问远端；
   - 部分 pending、部分远端拼接正确；
   - pre-write 提交阻塞时读仍从 pre-write 取。
7. pre-write：
   - TTL 提交不产生整块读；
   - 提交后 pre-write 条目释放；
   - 容量压力时提交/阻塞。
8. 端到端：
   - 512 字节冷写：`.ydcap` 1 笔写，pcap 只出现 512 字节 `WriteAt`；
   - 文件系统识别；
   - 图片预览；
   - 64 KiB 单帧。
9. 回归命令：

```bash
cd cache && cargo test
cd windows/host-media && cargo test
cd windows/rust-cli && cargo test
cd server && go test ./...
```

## 开发原则

1. **极简核心原则**：只做七处变化：4 KiB 块、readahead、large read 旁路、large write 旁路、
   temp→flush、flush 内存化、pre-write TTL 提交；resident/pre-write 现有逻辑不重写，不引入页级状态机或第二套写队列。
   UI 部分本轮不涉及。
2. **激进更新原则**：直接替换 32 KiB 默认值、temp 整块语义和 pre-write 整块物化；
   不保留旧块大小、旧 temp 路径或兼容开关。
3. **单一来源原则**：块大小只由 `block_size_bytes` 持有；容量只由块数配置持有；large read/write 阈值只由
   `large_read_bypass_bytes` / `large_write_bypass_bytes` 持有；
   远端写只由 flush worker 发起；pending/inflight 数据只有 flush 持有。
4. **边界检查原则**：块对齐在 `TouchedLayout` 入口校验；范围长度在 `AtIo` 入口
   校验；flush 只处理已合法范围，不重复判断块大小。
5. **结构重构与层次依赖原则**：flush 层只负责范围排队、重叠判断、合并和远端写；
   resident/pre-write 不感知 flush 内部状态；依赖方向为 cache → flush → AtIo。
6. **删除优先原则**：删除 temp 整块存储、`flush_active_temp`、pre-write 整块
   物化、文件 temp 后端、旧默认值和旧测试；不保留旧 temp 数据结构。
7. **测试覆盖原则**：覆盖 4 KiB 块、readahead 触发/不触发、large read/write 旁路、512 冷写、重叠提交、
   inflight 读、TTL 提交、容量压力和端到端单帧。
8. **文档跟随实现原则**：同步 cache README、host-media/rust-cli 文档和默认配置；
   删除 32 KiB 块、temp 整块回写和 pre-write 整块物化的旧描述。
9. **语言风格原则**：统一使用 `block`、`readahead`、`flush 层`、`pending`、
   `inflight`、`dirty range` 等术语；写清哪个入口做范围检查、哪个入口读哪一层。

轮次级约束：本轮只做上述七处变化；帧长度、64 KiB 业务上限和 compact 上限属于
[传输层 TODO](./todo-transport-frame-u32.md)。
