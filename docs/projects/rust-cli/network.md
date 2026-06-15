# rust-cli 网络实现

## 定位

本文档只描述当前 `rust-cli` 的网络盘实现口径。

它承接协议层之外的 client 侧策略，包括：

- connection 复用边界
- auth/open lane 的本地对象组织
- `NetworkMedia` 如何绑定 metadata
- `remote_backend_id` 如何参与本地重复拒绝
- `SessionDataChangedNotice` 的宿主处理方式
- session / connection 故障后的当前清理策略
- session 关闭后何时回收 connection

## 当前对象结构

当前 `rust-cli` 侧主结构固定为：

```text
CliHost
  -> NetworkMountRegistry
    -> GatewayConnection[*]
    -> MountedNetworkDisk[*]
      -> DiskSession
      -> NetworkMedia
```

关键对象职责如下：

### `GatewayConnection`

表示一条可复用的 `client-gateway` 业务连接，负责：

- client `Hello`
- framed transport 收发
- `request_id` 分配与请求配对
- `ConnHeartbeat`
- auth/open in-flight lane 互斥
- connection 内 `auth_id` 与 `session_id` 生命周期追踪
- `SessionDataChangedNotice` / `SessionCloseNotice` / disconnect 事件上报

它不负责：

- 盘对象元数据缓存
- 自动重试认证
- 自动重新打开 session

### `AuthGrant`

表示一次成功认证后的显式授权：

- `disk_id`
- `auth_id`

它只是 `SessionOpen` 的输入，不等于已打开会话。

### `DiskSession`

表示一条已打开 session：

- 持有 `GatewayConnection`
- 持有 `session_id`

它负责：

- `SessionDescribe`
- 对左侧公开 `ReadAt`
- 对左侧公开 `WriteAt`
- 在真正发单次共享数据面请求前统一吸收 `60KiB` 限制并拆片
- `Close`

它不负责：

- `ConnHeartbeat`
- connection 保活

### `MountedNetworkDisk`

表示 `NetworkMountRegistry` 中一条已经成功挂到 backend 的网络盘记录，当前承接：

- `addr`
- `disk_id`
- `remote_backend_id`
- `DiskSession`
- `disk_size_bytes`
- `read_only`
- `cache_enabled`

它负责：

- 作为本地已挂载网络盘的注册项
- 向宿主导出挂载结果和 debug 视图
- 参与 `(server_addr, remote_disk_id)` / `(server_addr, remote_backend_id)` 重复拒绝
- 在清理阶段保留足够的 session / addr 信息

它不负责：

- 实际读写
- 协议认证
- cache 内部行为

### `NetworkMedia`

表示真正挂到 backend 的网络盘介质视图，固定显式持有：

- `disk_id`
- `disk_size_bytes`
- `read_only`
- `cache_enabled`
- invalidation handler 分发器
- 一个实际数据路径
  - 直通 `Direct`
  - 或 `CachedRw`

`NetworkMedia` 不负责：

- 认证
- 建连
- connection heartbeat
- 自动重连
- 自动 reopen
- 共享数据面单次 `60KiB` 协议拆片
- `remote_backend_id` 重复拒绝
