# tauri-client 网络盘编辑开关待办

## 0. 背景

当前 `windows/tauri-client` 的网络盘编辑能力只支持：

- 磁盘名称
- 自动挂载
- 只读

这一轮要给网络盘磁盘卡片编辑功能新增两个开关：

- 缓存开关
- 压缩开关

本文件用于固定当前正式口径，避免后续实现时出现范围漂移、双轨语义或 UI/后端规则不一致。

## 1. 当前已确认范围

本轮只覆盖：

- `windows/tauri-client`
- `windows/network-core`

本轮明确不做：

- `draft` 阶段增加缓存/压缩开关
- 创建网络盘弹窗增加缓存/压缩表单
- 为兼容旧全局配置长期保留双轨逻辑

`draft` 阶段当前仍只要求填写必要字段：

- `serverAddr`
- `diskName`
- `claimCode`

缓存/压缩的初始值统一由后端按默认值写入，不在 draft UI 暴露。

## 2. 默认值

新增两个网络盘配置字段：

- `cacheEnabled`
- `compressionEnabled`

默认值统一为：

- `false`
- `false`

适用范围：

- 新建网络盘默认写入 `false`
- 旧持久化配置缺字段时按 `false` 解析

## 3. 缓存开关正式规则

缓存逻辑以 `rust-cli` 口径为准：

`cache actually enabled = is_rw && cache_enabled`

其中：

- `cache_enabled` 是用户配置的布尔开关
- `is_rw = !(configuredReadOnly || sourceReadOnly)`

也就是说：

- 只有“最终可写”的网络盘才允许实际走缓存
- 只读网络盘即使配置里有 `cacheEnabled = true`，运行时也不能走缓存

### 3.1 UI 可编辑规则

缓存开关不是实时热切换配置，必须遵守以下规则：

- `mounted` 时禁用修改
- `unmounted` 时允许修改
- `invalid` 时允许修改
- `sourceReadOnly = true` 时固定为关，并禁用修改

因此缓存开关在 UI 上的行为应为：

- 已挂载：禁用
- 源介质只读：显示关，禁用
- 未挂载/无效且源介质非只读：可编辑

### 3.2 生效时机

缓存开关不是实时生效项。

修改后只影响：

- 下一次挂载
- 下一次网络盘会话重建后重新挂载

当前已挂载实例不做运行时缓存路径热切换。

### 3.3 后端行为要求

`NetworkMedia` 不能再无条件对可写网络盘启用缓存。

应改为按以下条件决定路径：

- `read only` -> `Bypass`
- `read write && cacheEnabled = true` -> `CachedRw`
- `read write && cacheEnabled = false` -> `Bypass`

## 4. 压缩开关正式规则

压缩开关是实时配置，但语义是：

- 针对单个 `DiskSession`
- 不再使用 `network-core` 当前 process-level global runtime config

也就是说，`tauri-client` 的压缩和 `rust-cli` 不完全一致：

- `rust-cli` 当前可以接受更宿主化的配置路径
- `tauri-client` 这里必须按单盘、单 session 收束

### 4.1 生效时机

压缩开关修改后：

- 若当前网络盘存在 live `DiskSession`，应立即作用到该 session
- 若当前没有 live `DiskSession`，则只更新持久化配置，等下次建 session 生效

### 4.2 运行时归属

压缩的业务真状态属于“网络盘配置”，不是 `DiskSession`。

正确归属应为：

- 持久化配置 / `DiskRuntime::Network` 持有 `compressionEnabled`
- `DiskSession` 只持有它的运行时执行句柄

因此编辑流程必须是：

1. 更新网络盘配置真状态
2. 若当前存在 live session，则把新值同步到该 session 的 runtime config handle

不能反过来把 session handle 当成业务真状态来源。

## 5. network-core 改造口径

按开发原则，这一轮不应继续沿用：

- process-level default config
- 所有 session 共享一份 runtime config handle

应直接收敛到“每个 session 一份 runtime config”。

### 5.1 目标

`network-core` 需要从：

- `process_network_runtime_config_handle()`
- `DiskSession::new()` 隐式吃全局配置

收敛到：

- `DiskSession` 显式持有自己的 `NetworkRuntimeConfigHandle`
- session 创建时显式注入初始配置

### 5.2 原则依据

本改动直接对应以下正式原则：

- `激进更新原则`
- `单一真实来源原则`
- `删除优先原则`

因此不应为了迁移方便长期保留：

- 全局配置
- 单 session 配置
- 过渡桥接

三者并存的双轨结构。

## 6. tauri-client 改造范围

### 6.1 前端 TypeScript

需要补齐：

- `entities/disk/model.ts`
- `shared/api/diskClient.ts`
- `features/editDisk/EditDiskDialog.vue`
- 与网络盘展示相关的 UI 映射

目标：

- 让编辑请求支持 `cacheEnabled` / `compressionEnabled`
- 只在 `network` 磁盘显示这两个开关
- 正确体现缓存开关禁用条件

### 6.2 Tauri command / DTO

需要补齐：

- `src-tauri/src/commands/disk/dto.rs`
- `src-tauri/src/commands/disk/update.rs`
- 必要的 mapper / response DTO

目标：

- 更新命令能收发这两个字段
- 前端能拿到网络盘当前配置值

### 6.3 Rust 运行态与持久化

需要补齐：

- `src-tauri/src/state/disk_runtime.rs`
- `src-tauri/src/state/client_config.rs`
- `src-tauri/src/backend/persistence_service.rs`
- `src-tauri/src/backend/disk_service.rs`

目标：

- `DiskRuntime::Network` 持有 `cacheEnabled` / `compressionEnabled`
- 持久化配置支持新字段
- 旧配置缺字段时按默认值 `false`
- 更新磁盘配置时支持这两个字段

### 6.4 网络盘 session / media

需要补齐：

- `src-tauri/src/network/gateway_ops.rs`
- `src-tauri/src/state/network_client/*`
- `src-tauri/src/network/draft_flow.rs`
- `src-tauri/src/network/runtime_flow/rescan/*`
- `src-tauri/src/backend/network_media.rs`

目标：

- 新建 / 重建 / draft 打开的 `DiskSession` 都带显式 session config
- `OpenedNetworkDiskSession` 及 draft session 能承接单 session compression config
- `NetworkMedia` 按 `is_rw && cacheEnabled` 选择缓存路径

## 7. draft 阶段的固定口径

当前明确不在 draft 阶段暴露缓存/压缩开关，但不代表 draft session 可以继续吃旧默认值。

必须满足：

- draft UI 不新增开关
- draft session 初始配置按默认值 `compressionEnabled = false`
- draft 提交后落盘配置也写 `cacheEnabled = false`、`compressionEnabled = false`

也就是说：

- “不暴露选项”
- 不等于“允许 runtime 继续使用旧默认 true”

## 8. 编辑保存时的行为口径

### 8.1 缓存

- 若当前盘已挂载：前端禁用，不允许提交修改
- 若当前盘未挂载或无效：允许修改并持久化
- 若 `sourceReadOnly = true`：固定为关，不能改

### 8.2 压缩

- 允许在已挂载、未挂载、无效状态下修改
- 保存后更新持久化配置
- 若存在 live session，则实时更新该 session 的 compression handle

## 9. 测试要求

至少需要补以下测试窗口：

### 9.1 network-core

- `DiskSession` 不再依赖 process-level global config
- 不同 session 的 compression config 互不影响
- session runtime config 更新后，后续 write 请求立即按新配置编码

### 9.2 tauri-client Rust

- 旧配置缺字段时成功加载并补默认值
- 新建网络盘默认 `cacheEnabled = false`、`compressionEnabled = false`
- `sourceReadOnly = true` 时缓存路径不会启用
- `cacheEnabled = false` 时可写网络盘也不走缓存
- `compressionEnabled` 编辑后能实时作用到 live session

### 9.3 tauri-client 前端

- 仅网络盘显示缓存/压缩开关
- 已挂载时缓存开关禁用
- `sourceReadOnly = true` 时缓存开关显示关且禁用
- 压缩开关在编辑弹窗中可正常提交

## 10. 验收口径

完成后应满足以下结果：

1. 网络盘编辑弹窗存在缓存/压缩两个开关。
2. 两个开关默认值都为关。
3. draft 阶段不出现任何缓存/压缩表单项。
4. 缓存逻辑与 `rust-cli` 对齐：`is_rw && cache_enabled`。
5. 已挂载时缓存开关不可编辑。
6. 源介质只读时缓存开关固定为关且不可编辑。
7. 压缩不再依赖 process-level global config，而是按单个 `DiskSession` 生效。
8. 编辑压缩开关时，live session 能实时更新。

