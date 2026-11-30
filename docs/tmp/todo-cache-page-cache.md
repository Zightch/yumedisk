# Cache Flush 层范围写回 TODO

## 目标要求

把当前“temp 整块存储 + 整块 flush”改成“flush 层范围队列 + 范围写回”，
由 flush 层保证远端读写不重叠、不回退到旧值。resident 和 pre-write 基本保持
现有逻辑，只把提交目标从 temp 换成 flush。

本轮目标：

- flush 层接收 dirty range，不要求整 32 KiB 块，也不要求长度对齐。
- flush 层重新计算 dirty range 覆盖的远端范围；提交范围与正在 flush 的范围
  重叠时阻塞，直到重叠的远端写完成。
- flush 层是 cache 唯一向远端写数据的出口；同一时刻不允许两个重叠范围在飞。
- pre-write 在 TTL 到期后直接把 dirty range 提交给 flush，不再读整块覆盖再写回。
- resident 淘汰 dirty 块前先提交给 flush，flush 接管数据后才允许淘汰。
- 读请求优先读 flush 左侧的数据：resident、pre-write、flush pending / inflight；
  只有不被这些层覆盖的字节才读远端。
- 512 字节冷写不再产生“读 32 KiB、覆盖、写 32 KiB”的 RMW；flush 只写实际
  dirty range。

本轮不引入 4 KiB 页读缓存和 readahead；页级读缓存是后续独立改造。本轮先保证
范围写回和读写一致性。

前置条件：

- [传输层 TODO](./todo-transport-frame-u32.md) 允许 `ReadAt` / `WriteAt`
  使用任意 offset/length，最大 64 KiB。
- cache 网络侧不再要求 length 是 4 KiB 倍数。

## 当前现状

- `cache/src/cache` 的 temp 层按整块存储，`flush_active_temp` 按整块回写。
- `pre_write` 记录 partial block；TTL 到期或容量压力时
  `drain_pre_write_to_temp` 调用 `materialize_pre_write_block`：
  - 覆盖范围不是整块时，读回整个 `block_size_bytes`（默认 32 KiB）；
  - 覆盖 dirty range；
  - 写入 temp；
  - flush 再写整个 32 KiB。
- 冷写 512 字节的行为：
  - 写调用先进入 pre-write，立即返回，不读远端；
  - TTL、容量压力、同块读或 flush 触发物化时，远端读 32 KiB、写 32 KiB；
  - 逻辑写 512 字节，远端读/写各 32 KiB。
- 当前 32 KiB 块模型下所有远端读写都是整块对齐，块内不会出现在飞的重叠范围；
  改成范围写回后，必须由 flush 层重新建立同样的不重叠保证。
- `DiskSessionAtIo` 当前强制 `offset % block_size == 0 && length == block_size`；
  范围写回需要改成只校验 offset 4 KiB 对齐、length 1..65,536。

## 工作内容

1. 把 temp 层重写为 flush 层：
   - 数据单位从整块改为 dirty range；
   - 保留原 temp 的内存/文件后端，只改变存储和写回语义；
   - pending 队列保存尚未提交给远端的 dirty range，inflight 保存正在写的范围。
2. 实现 flush 提交接口：
   - `submit(range, data)` 在锁内合并 pending；
   - 如果新范围与 inflight 重叠，阻塞等待；
   - 不重叠时只进入 pending，不立即写远端。
3. 实现 flush worker：
   - 从 pending 取一批互不重叠的范围，标记为 inflight；
   - 调用 `AtIo.write_at` 写实际范围；
   - ack 后只清除本次 inflight 对应的范围；
   - 失败时保留 pending/inflight 数据并把错误上抛。
4. 改 pre-write：
   - TTL 到期不再 `materialize_pre_write_block` 读整块；
   - 直接把 covered ranges 提交给 flush；
   - 提交后 pre-write 条目可以释放，数据由 flush pending 继续提供。
5. 改 resident：
   - dirty resident 块淘汰前先提交给 flush；
   - flush 接管后才允许淘汰；
   - clean resident 淘汰不需要 flush。
6. 改 read 路径：
   - 先查 resident、pre-write、flush pending/inflight；
   - 对每段字节选择最新来源；
   - 未被左侧覆盖的字节才读远端；
   - 与 inflight 范围重叠的读直接用 inflight 数据，不读远端。
7. 删除旧结构：
   - `flush_active_temp` 的整块回写；
   - `drain_pre_write_to_temp` 的整块物化；
   - temp 层的整块存储语义和相关配置命名；
   - 旧测试、诊断字段和文档中的整块 temp 描述。
8. 用 512 字节冷写、重叠写、partial read、64 KiB 写和现有识别/预览负载回归。

## 实现细节

### 1. Flush 层数据结构

```text
FlushRange {
  offset: u64,
  data: Vec<u8>,
}

FlushLayer {
  pending: BTreeMap<u64, FlushRange>,   // 按 offset 排序，范围不重叠
  inflight: Vec<FlushRange>,            // 当前正在写的范围，范围不重叠
  inflight_generation: u64,
}
```

约束：

- `pending` 内所有范围互不重叠；新提交覆盖旧 pending 的重叠部分。
- `inflight` 内所有范围互不重叠；同一时刻只允许一批。
- 任何 `submit` 或 flush worker 操作都在 flush 锁内完成范围比较。
- `AtIo.write_at` 只接收实际 dirty range，不补零、不扩展到整块。

### 2. submit

```text
submit(new_range):
  lock flush
  while new_range overlaps inflight:
      wait flush_changed
  merge new_range into pending, overwriting overlapped pending bytes
  notify readers
  unlock
```

- 返回时数据已归 flush 层所有，读请求可以从 pending 拿到。
- 如果重叠 inflight，调用方阻塞；这包括 pre-write TTL worker 和 resident 淘汰。
- 如果 pending 已满，按现有 temp slot 预算阻塞，不丢数据。

### 3. flush worker

```text
loop:
  lock flush
  wait until pending non-empty
  take a batch of non-overlapping pending ranges
  move batch to inflight, bump generation
  unlock
  for each range:
      AtIo.write_at(range.offset, range.data)
  lock flush
  if success:
      remove only ranges from this generation from inflight
  else:
      keep data in inflight/pending and report error
  notify all
  unlock
```

- 一个 batch 内范围不重叠；batch 内顺序由 offset 升序决定。
- 同一时刻没有第二个重叠 batch，因此远端不会收到重叠范围的乱序写。
- `AtIo.write_at` 内部按传输层 64 KiB 上限拆帧时，TCP 顺序保证 batch 内顺序；
  外部不会有重叠范围插入。

### 4. read

```text
read(offset, buffer):
  for each byte range:
    if resident 覆盖且没有更新版本: 取 resident
    else if pre-write 覆盖: 取 pre-write
    else if flush pending/inflight 覆盖: 取 flush 数据
    else: 加入 remote_read 列表
  对 remote_read 合并连续范围，调用 AtIo.read_at
  把结果按范围拼回 buffer
```

- flush pending/inflight 的数据优先于远端。
- 读范围与 inflight 重叠时，不读远端那一段；直接从 flush 数据取。
- 读范围只与 pending 重叠时，同样从 flush 取。
- 读范围没有被任何左侧层覆盖的字节才读远端；如果这段与 inflight 不重叠，
  远端读不会看到写了一半的数据。

### 5. pre-write TTL

- `pre_write` 保留现有合并、容量、TTL 逻辑。
- TTL 到期时：
  - 取 covered ranges 和对应数据；
  - 按范围调用 `flush.submit`；
  - 成功后删除 pre-write 条目；
  - 不读远端、不补整块、不写 temp。
- 如果 submit 因重叠 inflight 阻塞，pre-write 条目保持，读仍可从 pre-write 取。

### 6. resident 淘汰

- dirty resident 块淘汰前：
  - 对 dirty ranges 调用 `flush.submit`；
  - submit 返回后 flush 已接管数据；
  - 再从 resident 删除。
- submit 阻塞时 resident 保留，不能先删后提交。
- clean resident 直接淘汰，不触发 flush。

### 7. 一致性不变量

1. **单一远端写出口**：cache 的远端写只由 flush worker 发起；其他层只提交范围。
2. **重叠写不并发**：`submit` 遇到 inflight 重叠必须阻塞；flush batch 内范围互不
   重叠；因此远端不会同时收到两个重叠范围。
3. **范围所有权唯一**：pending/inflight 的数据只有一个持有者；提交后 resident
   或 pre-write 不再把同一范围当作自己的最新数据。
4. **读优先左侧**：读先查 resident、pre-write、flush pending/inflight，再读远端。
5. **不丢最新写**：flush ack 只清除本次 generation 的范围；新提交的范围留在
   pending，不被旧 ack 删除。
6. **淘汰先提交**：resident/pre-write 删除脏数据前必须先让 flush 接管。
7. **范围精确**：`AtIo.write_at` 只写 dirty range，不扩大到整块，不补零。
8. **远端读不跨 inflight**：未被左侧覆盖的远端读范围不得与 inflight 重叠；重叠段
   从 flush 数据取。

这组不变量比“每页锁 + 版本”更简单：只用一个 flush 锁和一个 inflight 集合，
把重叠判断集中在 submit 和 read 两个入口。

### 8. 512 字节冷写

```text
write(page=N, offset=512, len=512)
  -> pre-write: 记录 512 字节
  -> 写调用返回成功，不读远端

TTL 到期
  -> flush.submit(offset=page_base+512, len=512)
  -> flush 写 512 字节到远端
  -> 没有 32 KiB 读、没有 32 KiB 写

read 同一范围
  -> 从 pre-write 或 flush pending/inflight 返回 512 字节
  -> 不读远端旧值
```

如果网络侧最终仍要求 `WriteAt.offset` 4 KiB 对齐，则 `page_base+512` 不能直接
提交；只能在 flush 层读回 4 KiB 页、覆盖 512、写整页。这是页级 RMW，不是范围
写回。传输层和 cache 必须先确认这一条。

### 9. 容量和配置

- 保留 `temp_slots` / `temp_backend` 作为 flush pending 的容量和存储后端；
  只改语义，不新增第二套存储。
- 现有 `block_size_bytes` 继续用于 resident/pre-write 的 32 KiB 块逻辑；
  本轮不把读块改成 4 KiB。
- `DiskSessionAtIo` 删除 `length == block_size` 和 `offset % block_size == 0`
  约束，改为：
  - `offset % 4096 == 0`
  - `1 <= length <= 65,536`
- 如果后续做页级读缓存，再单独替换 resident 块粒度。

## 测试工作

1. flush 范围：
   - 单笔 512 字节提交，远端只收到 512 字节写；
   - 两笔不重叠范围合并/并发；
   - 两笔重叠范围，第二笔在 inflight 完成前阻塞；
   - 同一范围连续写，后写覆盖前写。
2. 读一致性：
   - 写返回后立刻读，读到新数据；
   - flush inflight 时读同范围，不读远端旧值；
   - 读范围部分命中 pending、部分需要远端，拼接正确；
   - 读范围与 inflight 重叠时不发远端读。
3. pre-write：
   - TTL 到期直接提交，不产生整块读；
   - 提交后读仍从 flush pending 得到数据；
   - pre-write 容量压力时提交/阻塞行为。
4. resident：
   - dirty 淘汰先提交，再删除；
   - clean 淘汰不提交；
   - 提交阻塞时 resident 不提前删除。
5. flush 失败：
   - 远端写失败保留数据并上报；
   - 旧 ack 不删除新提交范围；
   - shutdown 时 pending/inflight 的处理。
6. 端到端：
   - 512 字节冷写：`.ydcap` 1 笔写，pcap 只出现 512 字节 `WriteAt`；
   - 32 KiB 顺序写：合并成合理的范围写，不出现 64 次 512 写；
   - 文件系统识别和图片预览回归；
   - 64 KiB 单帧传输。

## 开发原则

1. **极简核心原则**：只改 temp → flush 这一条写路径；resident/pre-write 的现有
   逻辑保留，不新增页级读缓存、readahead 或第二套写队列。UI 部分本轮不涉及。
2. **激进更新原则**：直接替换 temp 整块语义和 `flush_active_temp` 整块回写；
   删除 pre-write 的整块 RMW；不保留旧 temp 路径或兼容开关。
3. **单一来源原则**：远端写只由 flush worker 发起；pending/inflight 数据只有
   flush 持有；resident/pre-write 只提交，不各自维护一份远端写队列。
4. **边界检查原则**：offset/length 在 cache 入口和 `AtIo` 入口集中校验；
   flush 内部只处理已合法范围，不重复判断块大小或长度上限。
5. **结构重构与层次依赖原则**：flush 层只负责范围排队、重叠判断和远端写；
   resident/pre-write 不感知 flush 内部状态；依赖方向为 cache → flush → AtIo。
6. **删除优先原则**：删除 temp 整块存储、`drain_pre_write_to_temp`、
   `materialize_pre_write_block` 的整块读、`flush_active_temp` 和旧测试；
   不保留旧 temp 数据结构。
7. **测试覆盖原则**：覆盖 512 冷写、重叠/不重叠提交、inflight 读、TTL 提交、
   dirty 淘汰、失败保留、shutdown 和端到端范围写回。
8. **文档跟随实现原则**：同步 cache README、host-media/rust-cli 文档、
   `DiskSessionAtIo` 约束和 512 冷写行为；删除“temp 整块”“pre_write 必须
   整块物化”的旧描述。
9. **语言风格原则**：统一使用 `flush 层`、`pending`、`inflight`、`dirty range`、
   `covered range` 等术语；写清哪个入口判断重叠、哪个入口读取哪一层数据。

轮次级约束：本轮只做 temp → flush 和范围写回；4 KiB 页缓存、readahead 和
streaming 旁路不在本轮，等范围写回稳定后另立 TODO。压缩和帧长度属于
[传输层 TODO](./todo-transport-frame-u32.md)。
