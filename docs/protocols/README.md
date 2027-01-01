# 协议文档

这里收录跨子项目共享的协议定义。

协议层只定义跨模块交互的字段、消息、时序、失效事实和兼容要求，不含宿主内部结构、UI、CLI、缓存策略或工具规则。

## 索引

- [驱动 / App 协议](./driver-app/README.md)
- [网络协议](./network/README.md)

## 分工

- `protocols/driver-app/` 定义 `AppKernel`、`YumeDiskKMDF`、`YumeDiskSCSI` 之间的交互
- `protocols/network/` 定义 `client <-> gateway <-> storer` 之间的交互
- 宿主实现策略进入 `docs/projects/`
- 公共介质结构进入 `docs/public/`

线协议与进程内 ABI 分开：本目录只定义驱动/应用和客户端/服务端之间的消息字段、线格式、状态码与时序；ByteIO ABI 1、img 插件 ABI 2、Cache C 入口、AppKernel C ABI 等进程内接口不在这里定义，分别以 [`byteio/SPEC.md`](../../byteio/SPEC.md)、[`docs/public/img-sdk.md`](../public/img-sdk.md)、[`docs/public/byteio-sdk.md`](../public/byteio-sdk.md) 和 [`windows/AppKernel/AppKernel-SDK文档.md`](../../windows/AppKernel/AppKernel-SDK文档.md) 为准。线协议不承载 ByteIO 描述符或语言绑定结构。
