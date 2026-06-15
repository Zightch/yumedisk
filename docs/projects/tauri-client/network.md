# tauri-client 网络实现

## 定位

本文档描述 `tauri-client` 的正式 network client 实现口径。

它承接协议层之外的 client 侧内容，包括：

- `tauri-client` 的网络真状态边界
- `DiskRuntime`、`disksession`、`NetworkMedia` 的职责划分
- 创建网络盘对话框的 draft 生命周期
- `remote_backend_id` 的唯一性口径
- `SessionDataChangedNotice` 的宿主处理策略
- 重扫、挂载、拔出、删除的当前宿主策略
- 故障与 connection cleanup 的当前实现口径

## 当前对象结构

`tauri-client` 侧固定收口为：

```text
ClientState
  -> NetworkClientState
    -> connection_pool[server_addr]
    -> opened_sessions[(server_addr, remote_disk_id)]
    -> drafts[draft_id]
  -> DiskCatalog
    -> DiskRuntime[*]
  -> BackendRust
    -> managed disk
```

挂载态下额外存在：

```text
DiskRuntime
  -> NetworkMedia
    -> DiskSession
    -> metadata(SessionDescribe)
```

关键边界如下：

- `NetworkClientState` 持有 live connection、live `disksession` 和 draft
- `DiskRuntime` 只描述本地盘卡片与持久化配置
- `NetworkMedia` 只在真正挂载到 `BackendRust` 时构造

## 命名与唯一键

固定命名如下：

- `appsession`
  - 本机 `BackendRust + KMDF` 会话
- `connection`
  - 一条 `client-gateway` 业务连接
- `disksession`
  - 一条已打开的网络盘会话
- `local_disk_id`
  - 本地盘卡片与 `DiskRuntime` 标识
- `server_addr`
  - 服务器地址领域名
- `remote_disk_id`
  - 远端网盘标识
- `remote_backend_id`
  - 最近一次成功 `SessionDescribe` 获得的 backend 身份
- `auth_material`
  - 当前最小闭环直接保存原始 `claim_code`

当前重复拒绝固定为两个条件：

- `(server_addr, remote_disk_id)` 相同
- `(server_addr, remote_backend_id)` 相同

直接结果：

- 不允许重复添加同一远端盘
- 不允许同时添加同一 backend 的 `rw` 和 `ro`
- 不允许同时添加同一 backend 的多个 `ro`
- 检查范围至少覆盖正式 `DiskRuntime` 和当前 draft 项
- `remote_backend_id` 只在完成 `SessionDescribe` 后才能参与判断
