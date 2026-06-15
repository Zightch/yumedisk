# server 网络实现

## 定位

本文档只描述当前 server 侧实现口径。

它不定义协议字段，只描述：

- 程序边界与运行形态
- gateway 内部真源状态
- storer 的注册、watchdog 与重连策略
- `whole` 的内嵌网关方式
- 当前 bootstrap payload、metadata 真源与 `backend_id` 生成口径

## 程序关系

当前程序关系固定为：

```text
程序 gateway
程序 storer(role=storer | whole)
```

这里要明确区分：

- `gateway` 是独立程序
- `storer` 是独立程序
- `storer` 程序只有两个运行形态：
  - `role=storer`
  - `role=whole`

不再把 `gateway` 和 `storer role` 混写成同一层级的“角色枚举”。

## 当前三种运行形态

### gateway 程序

职责固定为：

- 对 client 提供 `Hello -> transport -> auth -> session -> data plane`
- 接收外部 storer 的 `StorerRegister`
- 持有 route / auth grant / session 三张真源表
- 负责 route 选择、认证、会话建立、共享数据面代理、notice bridge 与故障传播

### storer 程序 `role=storer`

职责固定为：

- 打开本地介质
- 主动连接 gateway
- 发送 `StorerRegister`
- 在 route connection 上承接 `SessionOpen / SessionDescribe / ReadAt / WriteAt / SessionCloseNotice`
- 在 `rw` 写入 committed 后，向受影响 `ro session` 发 `SessionDataChangedNotice`
- 维护 gateway 主动喂狗的 `LinkHeartbeat` watchdog

### storer 程序 `role=whole`

职责固定为：

- 打开本地介质
- 内嵌 gateway core
- 对 client 暴露完整 client-facing 监听口
- 固定把 route 路由到自己的本地导出集合
