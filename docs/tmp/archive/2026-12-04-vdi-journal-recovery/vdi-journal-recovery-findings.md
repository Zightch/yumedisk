# VDI 日志恢复发现

记录 2026-12-04 讨论时确认的事实。本文只用于追溯，不作为执行依据。

## 1. 非零尾会拒绝打开

`imgfmt_vdi_journal_tail_is_zero`（`imgfmt/src/vdi/journal.c:1413`）只在尾部全零时把未提交的扩展当作可回滚；恢复入口遇到既不是 cleared trailer、也不是旧格式头的非零尾时返回 `IMG_STATUS_LAYOUT_ERROR`。

触发条件：日志已经写到磁盘，但 apply/commit 还没完成时崩溃，尾部留下非零的 move 数据或未落地的 trailer。结果是镜像无法打开，而不是丢弃未提交日志后继续。

## 2. 清理标记是原地覆盖

`imgfmt_vdi_journal_clear`（`imgfmt/src/vdi/journal.c:501`）在唯一一份 512 字节 trailer 上原地写 cleared magic。写这 512 字节的过程中崩溃，恢复既认不出 END，也认不出 CLEARED，只能按布局错误处理。

## 3. CRC 覆盖区间不一致

写入时 CRC 只覆盖每个 move 的 `total_block_span` 字节（`imgfmt/src/vdi/journal.c:742-768`），目标偏移按 `span_padded` 步进；校验时读取 `[header, trailer)` 整段（`imgfmt/src/vdi/journal.c:1104-1135`），包含 move 数据之间的 padding。

触发条件：`span_padded != total_block_span`。此时一份写入成功的日志也会在恢复时 CRC 不匹配。两侧必须统一为“写 padding 并计入”或“都跳过 padding”。

## 4. 部分块丢弃没有进日志

`imgfmt/src/vdi/repair.c:623-690` 先把部分块 discard 计划成 fill op，等 move 应用完再执行；journal 只记录 move 和 target map，roll-forward 不重放 fill。

触发条件：apply moves 之后、执行 fill ops 之前崩溃。恢复会重放 move 和 map，但被丢弃的范围仍保留旧数据，目标镜像与提交意图不一致。

## 后续方向

1. 先写“坏日志安全处理矩阵”：未应用、已应用且 CRC 有效、已应用但记录损坏、无法识别的尾部，各允许什么动作。
2. 增加只读诊断入口：输出 header/trailer/start/apply 标记、CRC 期望值与覆盖区间、每条 move 记录和第一个坏字节偏移，而不是只返回 `LAYOUT_ERROR`。
3. 再决定默认打开策略：未提交日志可以安全丢弃；已应用且记录损坏时不应假装正常，应交给用户选择只读打开或显式修复。
4. 单独修 CRC 区间和 cleared trailer 的原子性；fill/discard 是否进日志需要单独定契约。
