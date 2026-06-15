# transport

`transport` 只定义 framed transport 与连接级边界。

- `TCP` 提供字节流
- transport 在连接级把字节流切成有边界的小帧
- 业务协议不反向定义 transport 内部实现策略
