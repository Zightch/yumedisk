# 网络协议

## 定位

这里收录网络盘相关的正式协议入口。协议和实现严格分层：

- 协议定义
- client 实现口径
- server 实现口径

## 正式入口

- [transport](./transport.md)
- [client-gateway](./client-gateway.md)
- [gateway-storer](./gateway-storer.md)
- [auth-routing](./auth-routing.md)
- [data-plane](./data-plane.md)

## 协议层固定边界

- `transport` 只定义 framed transport 和连接级边界
- `client-gateway` / `gateway-storer` 只定义 wire 语义与方向
- `auth-routing` 只定义授权、路由和会话标识的协议含义
- `data-plane` 只定义共享数据面的消息、状态和失效事实

不在这里定义：

- `rust-cli` 的对象结构
- `tauri-client` 的宿主状态
- `gateway` / `storer` 的内部表结构
- cache、UI、命令行或宿主清理策略

这些内容分别进入：

- [network-media](../../public/network-media/README.md)
- [rust-cli 网络实现](../../projects/rust-cli/network.md)
- [tauri-client 网络实现](../../projects/tauri-client/network.md)
- [server 网络实现](../../projects/server/network.md)
