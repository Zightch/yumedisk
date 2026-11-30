# Cache 页级缓存与范围写回 TODO

## 目标要求

把当前 32 KiB 块 cache 改成 4 KiB 页 cache + 自适应 readahead + 范围写回，
解决三类负载的放大和无效开销：

1. **文件系统识别**：4 KiB / 12 KiB 小读只取覆盖页，不再一次拉 32 KiB。
2. **图片预览/大文件一次性读**：64 KiB–1 MiB 读通过 readahead 合并成
   32/64 KiB 请求，避免每 4 KiB 发一次远端请求；一次性大扫描不长期占用 LRU。
3. **小写/元数据写**：以 4 KiB dirty page 记录，flush 合并连续脏页并按范围发送，
   不再整块 read-modify-write。

网络侧约束：

- 逻辑 offset 固定 4 KiB 对齐。
- 单次 `ReadAt` / `WriteAt` 的 length 不再要求是 4 KiB 倍数，可以是
  `1..65,536` 的任意长度；尾块不补齐。
- 帧格式、64 KiB 业务上限和 compact 上限属于
  [传输层 TODO](./todo-transport-frame-u32.md)，本文只改 cache 内部页粒度。

容量：

- 页大小固定 4 KiB。
- FIFO/LRU/temp/pre-write 的容量单位从“32 KiB 块”改为“4 KiB 页”。
- 默认容量按页数 ×8 配置，保持总字节与当前默认值一致。

## 当前现状

- `cache/src/cache/mod.rs` 以 `CacheConfig.block_size_bytes` 和 `TouchedLayout`
  管理块；默认 `block_size_bytes = 32 * 1024`。
- 读 miss 走 `ReadBlockAction::LoadRemote`，一次拉整个 32 KiB 块，再从块内复制
  请求范围。
- 小写走 pre-write / temp，物化时可能读回整块再覆盖，flush 按块回写；
  `worker.rs` 的 `drain_pre_write_to_temp` / `materialize_pre_write_*` 和
  `flush_active_temp` 都按整块工作。
- 2026-11-30 实测：
  - NTFS 识别：86 笔系统读、31 个唯一 32 KiB 块、105 次块触达，块复用率约
    70.5%；但单笔 4 KiB 读仍可能拉 32 KiB。
  - 图片预览：cache=true 时 142 笔系统读、1,879 个唯一 32 KiB 块、5.7% 块复用；
    cache=false 2.98 s，cache=true 4.06 s。
  - 全局 4 KiB 块对照：缩略图 16.85 s，服务端 15,007 笔 4 KiB `ReadAt`，
    比 32 KiB cache 慢 4.2 倍，说明不能只缩小块。
- 传输层目前把 64 KiB 读写拆成 `60 KiB + 4 KiB`；传输层 TODO 完成后，
  cache 可以直接把 32/64 KiB 范围交给 `AtIo`。

## 工作内容

1. 引入 4 KiB 页布局：
   - 统一 `PAGE_BYTES = 4096`；
   - 请求范围按页拆分，记录页索引和页内偏移；
   - 校验 offset 4 KiB 对齐、length 1..65,536。
2. 重写读路径：
   - 页命中直接从 resident 复制；
   - 页 miss 只拉覆盖页，不再拉整块；
   - 连续页 miss 合并为 32/64 KiB readahead 请求；
   - 单页随机读不触发大 readahead。
3. 增加 streaming/准入策略：
   - 一次性大顺序读（例如 >=64 KiB 且无命中）直接走 `AtIo`，不进入 resident；
   - 部分命中时缓存命中页，缺失范围按 streaming readahead 取回；
   - 一次性扫描页不挤占热页，保留 LRU 给重复访问。
4. 重写写路径：
   - 写按 4 KiB dirty page 记录，允许 partial page；
   - flush 合并连续 dirty page，按范围发送，不读回旧页；
   - 删除整块 read-modify-write 分支。
5. 调整配置和 API：
   - 删除 `block_size_bytes` 和 `cc block=`；
   - 新增 `readahead_bytes`（默认 32 KiB，最大 64 KiB）；
   - FIFO/LRU/temp/pre-write 容量改为页数，默认值 ×8；
   - `NetworkCacheDefaults`、`host-media`、`rust-cli`、`tauri-client` 同步
     新字段名。
6. 更新 diagnostics：
   - 记录页命中/未命中、readahead 字节、streaming 页数、dirty 范围数；
   - 删除块命中相关字段或改成页语义。
7. 删除旧结构：
   - 删除 `TouchedLayout` 的 32 KiB 块语义；
   - 删除整块 `LoadRemote`、pre-write RMW、整块 flush；
   - 删除旧块配置、旧测试和旧文档描述。
8. 用识别、图片预览、4K stride 32K、64 KiB 单帧四组负载回归。

## 实现细节

### 1. 页布局

```text
PAGE_BYTES = 4096
page_index = offset / PAGE_BYTES
page_offset = offset % PAGE_BYTES
```

固定约束：

- `offset % PAGE_BYTES == 0`
- `1 <= length <= 65,536`
- `length` 不要求 4 KiB 倍数
- 跨页请求拆成 `(page_index, page_offset, chunk_len)` 列表

页布局只保留一个 4 KiB 常量，不在 cache、host-media、rust-cli 各写一份。

### 2. 读路径

```text
read_locked(offset, buffer):
  split buffer into page spans
  for each span:
    if page resident:
      copy resident page slice
    else:
      add span to miss set
  coalesce contiguous miss pages into ranges
  for each range:
    if range is a one-pass large read:
      read AtIo directly, mark streaming, do not insert resident
    else:
      fetch range with readahead cap
      insert pages into resident
      copy requested slices
```

readahead 规则：

- 默认 `readahead_bytes = 32 KiB`，最大 64 KiB；
- 连续 miss 页数 >= 2 时，按 `readahead_bytes` 合并请求；
- 单页 miss 只取该页；
- 请求本身已覆盖的范围不重复预取；
- 预取范围不跨过 `MAX_DATA_PLANE_RAW_BYTES`，由 `AtIo` 再按上限拆分。

### 3. streaming/准入

- `length >= 64 KiB` 且页命中数为 0：走 `AtIo` 直读，不插入 resident。
- 部分命中：命中页直接复制，缺失范围按 streaming 方式读取，取回的页标记为
  `streaming`，优先淘汰。
- `length < 64 KiB` 且连续访问：进入页 cache 和 readahead。
- 不把“是否 streaming”做成第二套缓存；页记录只多一个准入标记，读写路径共用。

### 4. 写路径

dirty page：

```text
DirtyPage {
  page_index: u64,
  valid_ranges: Vec<(page_offset, bytes)>,
}
```

- partial page 写只记录实际字节范围；
- 同一页多次写合并覆盖区间；
- flush 扫描连续 dirty page，合并成不超过 64 KiB 的范围；
- 不为了写 4 KiB 去读回旧页；需要读旧数据时由读路径按页加载；
- 删除 `pre_write` 物化读回整块的路径；
- `discard_pending` 直接丢弃 dirty page，不等待 flush。

### 5. 容量和配置

默认页数按 32 KiB 默认值 ×8：

```text
fifo_pages = 1536 * 8 = 12288
lru_pages = 768 * 8 = 6144
temp_pages = 384 * 8 = 3072
pre_write_pages = 768 * 8 = 6144
```

`NetworkCacheDefaults`：

- 删除 `block_size_bytes`；
- 新增 `readahead_bytes: u32`，默认 32 KiB，最大 64 KiB；
- `fifo_capacity_pages` / `lru_capacity_pages` / `temp_pages` /
  `pre_write_pages` 替换旧 block 字段。

`rust-cli` 的 `cc`：

- 删除 `block=<bytes>`；
- 新增 `ra=<bytes>`；
- 输出使用 `page_bytes=4096`、`readahead_bytes=...`。

`tauri-client` 同步字段名，不保留旧 `block` 参数。

### 6. AtIo

`DiskSessionAtIo`：

- 删除 block size 参数和块对齐假设；
- 只校验 offset 4 KiB 对齐、length 上限；
- 读写接受任意长度；
- 由 `AtIo` 负责按 `MAX_DATA_PLANE_RAW_BYTES` 拆成传输层允许的帧。

### 7. 删除清单

- `TouchedLayout` 块布局和 32 KiB 常量；
- `ReadBlockAction::LoadRemote` 的整块加载；
- `pre_write` 的整块 RMW 物化；
- `flush_active_temp` 的整块回写；
- `block_size_bytes` 配置和 `cc block=`；
- 旧块语义测试、diag 字段和文档。

## 测试工作

1. 页边界：
   - offset 4 KiB 对齐；
   - length 1 / 4095 / 4096 / 4097 / 12 KiB / 32 KiB / 64 KiB；
   - 尾块不补齐，跨页复制正确。
2. 读路径：
   - 单页 miss 只产生 1 页远端读；
   - 连续 2–8 页 miss 产生 32/64 KiB readahead；
   - 4 KiB stride 32 KiB 不产生 32 KiB 过度读取；
   - 页命中不访问远端。
3. streaming：
   - 64 KiB 无命中直读不插入 resident；
   - 部分命中只取缺失范围；
   - 大扫描不驱逐热页。
4. 写路径：
   - partial page 写不读旧页；
   - 连续 dirty page 合并成范围写；
   - 间隔 dirty page 不合并；
   - discard 后不等待 flush；
   - 写回失败向上传播。
5. 并发和故障：
   - 同页并发读/写；
   - readahead 与 flush 并行；
   - stop/shutdown 时不丢 dirty page；
   - 远端错误映射到 `CacheError`。
6. 端到端：
   - NTFS 识别：4 KiB 读不再拉 32 KiB，块复用率保持；
   - 图片预览：请求数接近 readahead 预期，总时间不超过 direct；
   - 4 KiB stride 32 KiB：网络字节不再 8×；
   - 64 KiB 单帧：cache 到 AtIo 一次范围请求。
7. 回归命令：

```bash
cd cache && cargo test
cd windows/host-media && cargo test
cd windows/rust-cli && cargo test
cd server && go test ./...
```

## 开发原则

1. **极简核心原则**：只保留 4 KiB 页 cache 这一条读路径，不做块/页双模式、
   不做开关回退；先做通页命中、readahead、范围写回三条最小路径。UI 部分本轮
   不涉及。
2. **激进更新原则**：直接替换 32 KiB 块 cache 和 `block_size_bytes` 配置；
   删除旧块语义，不兼容旧 `cc block=` 参数和旧 cache 行为。
3. **单一来源原则**：页大小只有一个 `PAGE_BYTES = 4096`；readahead 只由
   `readahead_bytes` 持有；容量单位只由页数配置持有；AtIo 上限只在协议边界
   检查一次。
4. **边界检查原则**：offset/length、页对齐、最大长度在 cache 入口和 AtIo 边界
   集中校验；worker 和 resident 不再重复判断块对齐或长度上限。
5. **结构重构与层次依赖原则**：把页布局、resident、readahead、dirty 拆成
   最小模块，依赖方向为 cache 编排 → 页/状态 → AtIo，不让页层反向依赖
   host-media 或 rust-cli。
6. **删除优先原则**：优先删除 `TouchedLayout` 块语义、整块 `LoadRemote`、
   pre-write RMW、整块 flush、旧配置和旧测试；不保留“以后可能用”的块路径。
7. **测试覆盖原则**：覆盖页边界、readahead 触发/不触发、streaming、partial
   page、dirty 合并、并发、shutdown 和三类端到端负载；删除验证旧块行为的测试。
8. **文档跟随实现原则**：同步 cache README、host-media/rust-cli/tauri 文档、
   `cc` 参数说明和协议中的 offset/length 描述；删除 32 KiB 块、`block=` 和
   “length 必须 4 KiB 倍数”的旧说法。
9. **语言风格原则**：统一使用 `page`、`readahead`、`dirty page`、`range write`、
   `streaming` 等术语；写清谁在哪个入口处理哪个范围、失败返回什么，不用
   “优化一下”“处理缓存”这类没有对象的描述。

轮次级约束：本轮只改 cache 页层和范围写回；帧格式、64 KiB 业务上限和 compact
上限属于 [传输层 TODO](./todo-transport-frame-u32.md)，不在本文件重复实现。
