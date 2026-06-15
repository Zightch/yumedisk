# tauri-client 网络重扫并发与增量刷新待办

已完成内容统一归档到 [docs/progress/README.md](/C:/Users/Zightch/Desktop/driver/docs/progress/README.md) 及对应日期文件；本文件只保留当前未完成目标。

## 1. 当前总目标

把 `tauri-client` 网盘重扫收成“连接级并行 + 单盘完成即刷新卡片”的实现，同时保持当前全局重扫状态机不变：

- 不同 `server_addr` 允许并行 `connect -> auth -> open -> describe`
- 同一 `server_addr` 内继续保持单 connection / 单 auth-open lane
- 单个 `DiskSession` 一旦完成当前轮状态更新，就立刻同步到对应卡片
- 顶部重扫按钮仍只由整次重扫的 `started / finished / failed` 生命周期控制

## 2. 当前现状

### 2.1 当前重扫执行模型

当前 `tauri-client` 的网络重扫已经收成四段：

1. 收集全部网络盘任务
2. 按 `server_addr` 汇总分组
3. 为每个盘获取 candidate
4. 统一裁决并统一提交

正式文档已经明确目标模型是：

- 不同 `server_addr` 的建连、认证、打开、重扫可并发推进
- 同一 `server_addr` 内继续遵守单 connection 的 auth/open lane 互斥

但当前实现还没有兑现这条口径。

### 2.2 当前真正的串行点

当前串行有两层：

- 网络重扫主循环当前按 `for plan in plans` 逐个 server 执行
- 单个 server 内 `tasks.iter()` 也是逐盘串行拿 observation

因此现在的行为不是“多 server 同时连、各自单飞”，而是：

- 先完整扫完一个 `server_addr`
- 再扫下一个 `server_addr`
- 同一 server 内再逐盘 `auth/open/describe`

### 2.3 当前全局锁还把 fresh connect 串住了

当前 `gateway_ops::acquire_connection()` 会在持有全局 `NetworkClientState` 锁时进入 `ConnectionPool::acquire_connection()`，而后者会直接执行 `connection.connect()`。

这意味着即使外层把 server 级 resolve 改成并发：

- 不同 `server_addr` 的 fresh connect 也仍会互相阻塞
- 因为 `connect()` 这段网络 I/O 还在全局锁里

所以这轮并发改造的第一闸口，不是先改 worker，而是先把连接池锁边界收清。

### 2.4 当前卡片刷新粒度

当前主页卡片刷新链路是：

- 后端发 `network-runtime-changed`
- 前端收到后重新 `query_home_disk_list`
- 列表整体替换为最新快照

当前网络重扫只在 server 级 commit 后才发一次刷新，因此一个 server 里如果有多个盘：

- 前面的盘即使已经完成 `auth/open/describe`
- 只要该 server 这一批还没统一 commit
- 对应卡片就不会提前更新

### 2.5 当前重扫按钮状态机

当前顶部重扫按钮的 `loading` 完全由独立生命周期事件控制：

- `runtime-rescan-state-changed: started`
- `runtime-rescan-state-changed: finished`
- `runtime-rescan-state-changed: failed`

主页列表刷新不会决定按钮何时退出 loading。

这条边界必须保留；这轮不能因为引入“单盘增量刷新”而把按钮收口再次打散。

## 3. 这轮要做什么

### 3.1 连接池并发边界收口

- 把 `ConnectionPool` 改成按 `server_addr` 独立建连闸口
- 去掉“持有全局 `NetworkClientState` 锁直接执行 `connect()`”的现状
- 固定同一 `server_addr` 同时最多一个 active connecting 过程
- 允许不同 `server_addr` 的 fresh connect 真正并行

建议内部状态收成按地址唯一 entry，例如：

- `Ready(connection)`
- `Connecting(...)`

重点不是做复杂抽象，而是把“连接建立”从全局大锁里拿出来，同时保持同地址只有一个连接建立过程。

### 3.2 网络重扫改成连接级并行

- 保留第 2 段“按 `server_addr` 分组”
- 把第 3 段改成“每个 `server_addr` 一条 worker 并发 resolve”
- 不改同一 connection 内 `auth/open` 串行语义
- 主线程仍然负责统一接收结果、更新 runtime、保存和发事件

这轮不是做“每个 DiskTask 都起一条并发链”，而是只做“每个 server 一条 lane”。

### 3.3 单盘完成即刷新卡片

- 每个 server worker 在单个 task 完成 observation 后，立刻把结果送回主线程
- 主线程基于“当前该 server 已观测结果”重算该 server 当前已知 action
- 把已可确定的 runtime 结果先写回卡片状态
- 立刻发 `network-runtime-changed`

这里的“立刻刷新卡片”固定只指：

- runtime 卡片状态先更新
- 前端立刻看见状态变化

不等于：

- 提前做最终 `opened_session` 接管
- 提前做最终 cleanup
- 提前结束整次 rescan

### 3.4 保持 authoritative 最终提交不变形

- `opened_sessions` 插入/替换、stale session cleanup、connection cleanup 仍在 server 级最终提交统一处理
- `(server_addr, remote_backend_id)` 冲突裁决规则保持不变
- 允许卡片先展示阶段性结果，若后续同 server 出现冲突，再由最终裁决修正

这意味着：

- 同一 server 内某个盘先成功时，卡片可以先从 `invalid` 变回 `unmounted`
- 但如果后面同 server 又扫出同 backend 的冲突盘，最终仍可能再被修正为 `invalid(网络盘后端冲突)`

这是当前 authoritative 裁决模型的自然结果，不在这轮改动范围内消除。

### 3.5 前端刷新单飞保护

- 收紧 `network-runtime-changed` 触发的主页列表刷新
- 避免旧请求晚返回覆盖新快照
- 保持前端仍然通过 `query_home_disk_list` 读后端真源
- 不改变 `rescanLoading` 的来源与结束条件

也就是说，这轮不让前端自己缓存“局部 patch 状态”，而是：

- 后端先把 runtime 真状态写好
- 前端始终重新读同一份列表真源

### 3.6 测试与归档

- 补覆盖不同 `server_addr` 并行、同 server 串行、单盘增量刷新和最终状态收束的测试
- 覆盖连接闸口、worker 并行、事件触发和前端刷新保护窗口
- 完成后即时归档到对应 `docs/progress/YYYY-MM-DD.md`

## 4. 这轮明确不做什么

- 不改 `runtime-rescan-state-changed` 的状态机和按钮 loading 收口
- 不重做 `network-core` 的同 connection auth/open lane 互斥模型
- 不把同一 `server_addr` 内的多个 task 改成并行 auth/open
- 不新增“单卡 patch API”或前端本地拼装状态
- 不修改当前 backend 冲突裁决规则
- 不重做 `opened_sessions` / cleanup 的最终归属模型
- 不顺手扩大到挂载、拔出、draft 或其他网络工作流
- 不顺手引入新的全局任务调度层或复杂线程池抽象

## 5. 预计改动点

### 5.1 后端 Rust

- `windows/tauri-client/src-tauri/src/state/network_client/connection_pool.rs`
  - 连接池 entry 状态重构
  - 同地址单 connecting / 不同地址可并行
- `windows/tauri-client/src-tauri/src/state/network_client/mod.rs`
  - 视需要调整 connection acquire 入口
- `windows/tauri-client/src-tauri/src/network/gateway_ops.rs`
  - 配合连接池新 acquire 语义
- `windows/tauri-client/src-tauri/src/network/runtime_flow/rescan/observe.rs`
  - 支持单 task observation 向主线程增量上报
- `windows/tauri-client/src-tauri/src/network/runtime_flow/rescan/resolve.rs`
  - 支持基于“当前 server 已观测结果”重算阶段性 action
- `windows/tauri-client/src-tauri/src/network/runtime_flow/rescan/commit.rs`
  - 视需要拆出“阶段性 runtime 更新”和“最终 authoritative commit”
- `windows/tauri-client/src-tauri/src/workflow/runtime_rescan.rs`
  - server worker 并发
  - 主线程接收增量进度、局部更新 runtime、发刷新事件
  - 保持 started/finished/failed 状态机不变

### 5.2 前端

- `windows/tauri-client/src/features/homeBootstrap/useHomeBootstrap.ts`
  - `network-runtime-changed` 刷新单飞保护
  - 防止旧查询结果覆盖新列表

### 5.3 测试

- `windows/tauri-client/src-tauri/src/network/runtime_flow/rescan/tests.rs`
  - 增加连接级并行和阶段性结果测试
- 如有必要，补 connection pool 单测
- 如有必要，补前端列表刷新保护测试

## 6. 实施顺序

1. 先改连接池锁边界，确保不同 `server_addr` 的 fresh connect 真能并行
2. 再把 network rescan 外层改成 server 级 worker 并发
3. 再补单 task observation 的主线程增量提交与 `network-runtime-changed`
4. 再补前端刷新单飞保护
5. 最后补测试、验收和进度归档

## 7. 当前唯一下一步

先重构 `windows/tauri-client/src-tauri/src/state/network_client/connection_pool.rs`，把 `connect()` 从全局 `NetworkClientState` 锁内移出去，并收成“同 `server_addr` 单 connecting、不同 `server_addr` 可并行”的唯一连接闸口。
