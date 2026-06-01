# `DiskSession` 左侧拆片收口清单

## 0. 定位

这份清单只讨论一件事：

- 把共享数据面单次 `60KiB raw` 的拆片职责从 `NetworkMedia` 收回到 `DiskSession`

本轮只讨论下面这条接入面：

- `NetworkMedia <-> DiskSession`

本轮明确不讨论：

- server 侧改动
- 协议定义变更
- `60KiB` 语义变更
- cache 块对齐语义变更
- 真实容量判断归属变更
- 业务层额外恢复语义

## 1. 当前现状

### 1.1 当前职责分布

当前实现里：

- `NetworkMedia` 负责基于 `SessionDescribe.disk_size_bytes` 做真实越界判断
- `NetworkMedia` 负责 `ro` 旁路和 `rw` cache 路径分流
- `DiskSessionAtIo` 负责 cache 右侧块对齐约束
- `DiskSessionAtIo` 负责最后尾块的真实前缀裁剪和本地补 `0`
- `DiskSession` 负责单次 `ReadAt / WriteAt` 请求的协议收发

这些职责本身没有问题，问题在于 `60KiB` 拆片的位置。

### 1.2 当前 `60KiB` 拆片落点

当前 `60KiB` 拆片不在 `DiskSession`，而在 `NetworkMedia` 内部各条出站路径上各写一遍。

`rust-cli` 当前有 4 处：

- `windows/rust-cli/src/network/network_media.rs`
- `read_session_bytes()`
- `write_session_bytes()`
- `read_session_bytes_for_cache()`
- `write_session_bytes_for_cache()`

`tauri-client` 当前也有同样 4 处：

- `windows/tauri-client/src-tauri/src/backend/network_media.rs`
- `read_session_bytes()`
- `write_session_bytes()`
- `read_session_bytes_for_cache()`
- `write_session_bytes_for_cache()`

也就是说，当前不是两套不同规则，而是同一条 `60KiB` 拆片规则被重复实现了两遍客户端，再在每个客户端里分散成两条路径。

### 1.3 当前 `DiskSession` 的状态

当前 `DiskSession::read_at()` / `write_at()` 的签名表面上接受任意长度切片，但真实行为仍然是“只处理单次请求”：

- `read_at(len > 60KiB)` 会在组包时失败
- `write_at(len > 60KiB)` 会在组包时失败
- 失败根因是底层 `ReadAtRequest / WriteAtRequest` 仍按单次 `1..60KiB` 校验

这意味着：

- `DiskSession` 现在还不是共享数据面的最终边界闸口
- `60KiB` 这个协议约束没有在唯一入口收住
- 上层必须知道并重复承担这条协议限制

### 1.4 当前结构问题

按开发原则看，当前结构主要有 4 个问题：

1. 违反单一真实来源原则

- `60KiB` 拆片决策没有唯一归属
- 同一条协议约束散在 `NetworkMedia` 多个 helper 里

2. 违反边界闸口原则

- `60KiB` 属于共享数据面单次请求约束
- 这条约束应由 `DiskSession` 统一吸收，而不是由上层介质路径各自兜底

3. 违反删除优先原则

- 现状通过重复 helper 维持行为一致
- 不是唯一实现

4. 违反结构重构原则

- `NetworkMedia` 混入了本不属于介质层的协议拆片逻辑
- `DiskSession` 反而没有成为共享数据面发送边界的唯一入口

## 2. 本轮重构目标

本轮目标只收成一句话：

- `DiskSession` 左侧吸收任意长度字节 I/O，请求进入共享数据面前由 `DiskSession` 统一按 `60KiB` 拆片

收口后职责固定为：

- `NetworkMedia` 不再处理任何 `60KiB` 拆片
- `DiskSessionAtIo` 不再处理任何 `60KiB` 拆片
- `DiskSession` 成为共享数据面单次请求限制的唯一吸收点

## 3. 重构后目标边界

### 3.1 `NetworkMedia`

保留：

- 基于真实 `disk_size_bytes` 的越界判断
- `ro` 旁路 / `rw` cache 分流
- invalidation、drop、temp 清理

删除：

- 所有面向 `DiskSession` 的 `60KiB` 拆片 helper

### 3.2 `DiskSessionAtIo`

保留：

- cache 右侧块对齐检查
- 逻辑尾块裁剪
- 尾块读补 `0`
- 尾块写丢弃超出真实 EOF 的逻辑尾部

删除：

- 任何 `60KiB` 分片感知

### 3.3 `DiskSession`

新增正式职责：

- 左侧接受任意长度 `read_at` / `write_at`
- 在真正发单次协议请求前按 `60KiB` 拆成多个子请求
- 逐片推进 offset 和剩余 buffer

内部建议收口为两层：

- 对外公开的 `read_at()` / `write_at()`：任意长度语义
- 对内私有的单次请求 helper：单次 `<= 60KiB` 语义

这样可以把“协议单次限制”和“上层字节 I/O 语义”明确分层。

## 4. 非目标

本轮明确不做：

1. 不把真实容量判断下沉到 `DiskSession`

- `disk_size_bytes` 仍由 `NetworkMedia` 基于 metadata 管

2. 不改 cache 尾块模型

- `DiskSessionAtIo` 的逻辑尾块裁剪 / 补零语义保持不变

3. 不改协议 wire

- 单次 `ReadAt / WriteAt` 仍然保持现有 `60KiB raw` 约束

4. 不改 server 行为

- server 继续只处理单次合法请求

5. 不引入双轨接口

- 不长期保留“上层自己拆片”和“`DiskSession` 内部拆片”两套路径并存

## 5. 工作内容

### 5.1 `network-core`

任务目标：

- 让 `DiskSession` 自己吸收大于 `60KiB` 的读写请求

工作内容：

1. 在 `DiskSession` 内新增单次请求 helper

- 例如按读写拆成私有 `*_once` 逻辑
- 这些 helper 继续只负责单次协议请求编解码和收发

2. 重写公开 `read_at()` / `write_at()`

- 公开接口改为循环拆片
- 每片长度固定为 `min(remaining, 60KiB)`
- 每片独立走一次单次 helper

3. 统一错误语义

- 拆片过程中任一子请求失败，整体立刻返回该错误
- 不额外发明新的聚合错误模型

4. 保持 session terminal 语义不变

- 仍只按当前既有规则处理 terminal error
- 本轮不借重构顺手改 session 生命周期模型

### 5.2 `rust-cli`

任务目标：

- `NetworkMedia` 不再承担协议拆片职责

工作内容：

1. 删除 `MAX_DATA_PLANE_RAW_BYTES` 在 `network_media.rs` 中对拆片 helper 的直接依赖

2. 删除下面 4 个 helper，或收束为直接透传调用：

- `read_session_bytes()`
- `write_session_bytes()`
- `read_session_bytes_for_cache()`
- `write_session_bytes_for_cache()`

3. 让以下路径直接调用 `DiskSession::read_at()` / `write_at()`

- `ro` 旁路路径
- `DiskSessionAtIo` 右侧真实前缀读写路径

4. 保持下面语义不变

- 真实越界判断仍在 `NetworkMedia`
- cache 右侧尾块裁剪 / 补零仍在 `DiskSessionAtIo`
- cache 错误映射仍在 `NetworkMedia`

### 5.3 `tauri-client`

任务目标：

- 与 `rust-cli` 保持同构边界

工作内容：

1. 按 `rust-cli` 同样方式删除 `NetworkMedia` 内部拆片 helper

2. 让 `tauri` 侧 `NetworkMedia` 直接依赖 `DiskSession` 的任意长度语义

3. 保持 tauri 与 rust-cli 的 `NetworkMedia` 逻辑等价

## 6. 测试要求

### 6.1 `network-core`

至少补或改下面几类测试：

1. `DiskSession::read_at(len <= 60KiB)` 仍保持单次请求行为
2. `DiskSession::read_at(len > 60KiB)` 会自动拆成多次请求
3. `DiskSession::write_at(len <= 60KiB)` 仍保持单次请求行为
4. `DiskSession::write_at(len > 60KiB)` 会自动拆成多次请求
5. 多片过程中第二片失败时，整体立即返回错误
6. offset 递增与剩余长度推进准确无误

### 6.2 `rust-cli`

至少补或调整下面几类测试：

1. 原先验证 `NetworkMedia` 旁路路径拆片的测试要改成验证“`NetworkMedia` 直接调用后，`DiskSession` 仍能完成大块 I/O”
2. cache 右侧跨 `60KiB` 的读写测试仍需保留
3. 尾块裁剪 / 补零测试仍需保留
4. drop / flush / invalidation 测试不应因拆片职责迁移而退化

### 6.3 `tauri-client`

测试要求与 `rust-cli` 同步：

- 同样验证职责迁移后边界不变
- 同样清理旧的 `NetworkMedia` 拆片假设

## 7. 实施原则

本轮必须遵守下面几条开发原则：

1. 极简核心原则

- 只把 `60KiB` 拆片归位到 `DiskSession`
- 不顺手扩成新的抽象层或多套接口模型

2. 单一真实来源原则

- 共享数据面单次请求长度约束只保留一个最终决策点
- 这个决策点固定收在 `DiskSession`

3. 边界闸口原则

- 协议单次 `60KiB` 限制属于 `DiskSession` 发送边界
- 真实容量约束属于 `NetworkMedia` 介质边界
- 两类约束不能混在同一层反复兜底

4. 删除优先原则

- 重构完成后删除 `NetworkMedia` 里的旧拆片逻辑
- 不保留双轨路径

5. 测试覆盖原则

- 重点补大块 I/O、跨片失败、cache 右侧跨片、尾块组合窗口

## 8. 完成判定

满足下面几点即可视为本轮完成：

1. `DiskSession` 对左侧 `read_at()` / `write_at()` 已支持任意长度请求
2. `NetworkMedia` 两端不再自行做 `60KiB` 拆片
3. `rust-cli` 与 `tauri-client` 的 `NetworkMedia` 边界重新对齐
4. cache 右侧尾块语义保持不变
5. 相关测试已按新边界通过
