# server

这里收录 server 侧实现文档和代码组织入口。

## 方向术语

本子项目按服务端视角使用“上行/下行”：

- 上行：服务端→客户端。
- 下行：客户端→服务端。

离开本目录的公共文档不使用裸“上行/下行”，统一写明确的物理方向。

## 索引

- 构建、运行与配置：[server/README.md](../../../server/README.md)
- 网络实现：[network.md](./network.md)

## 入口与目录

- `server/cmd/gateway`：gateway 程序入口，加载 gateway 配置后启动 client listener 和 storer listener。
- `server/cmd/storer`：storer 程序入口，按配置 `role` 启动 `storer` 或 `whole` 形态。
- `server/internal/config`：配置文件加载、校验、首次运行模板和 TLS 相对路径解析。
- `server/internal/auth`：claim code 解析、auth verifier 和 challenge token。
- `server/internal/bootstrap`：Hello、TLS runtime 和 listener 连接数上限。
- `server/internal/frame`：4 字节长度帧定界和完整 payload 读写。
- `server/internal/proto`：消息头、状态码、body 编解码和 compact 版本协商。
- `server/internal/session`、`server/internal/sessionstatus`：会话记录、会话错误与 wire 状态映射。
- `server/internal/sessionio`：传输会话状态、控制 lane、数据调度、读写准入与优先级 writer；子目录
  `writer`、`frameclass`、`capacity` 分别放发送队列、帧分类和带宽估计。
- `server/internal/storage`：文件、mmap 与内存后端，以及读写并发门控。
- `server/internal/storer`：本地 backend、`rw`/`ro` 导出、storer 与 whole 运行时；`session` 子目录
  放会话服务，`gateway` 子目录放 local adapter、共享 `SessionDataPlane` 和 storer 侧 link。
- `server/internal/gateway`：gateway 运行时；`client` 子目录放 client-facing 认证、会话代理、连接
  和 notice，`storer` 子目录放 route 注册、gateway-storer 链路与 RPC。
- `server/internal/route`、`server/internal/heartbeat`：route 注册表和共享连接看门狗。

## 适用范围

- 协议字段和 wire 语义进入 `docs/protocols/network/`
- 本目录只描述 gateway、storer、whole 的实现说明和内部状态范围

## 磁盘格式

- `server` 侧后续使用 `mkfs` 格式插件能力，包括 `yumedisk-img.vmdk.dll/.so`、`yumedisk-img.vhd.dll/.so`、`yumedisk-img.qcow2.dll/.so` 和 `yumedisk-img.vhdx.dll/.so`。
- `tauri-client` 除固定内置 `raw` 外对所有格式插件一视同仁：存在对应 `yumedisk-img.<format>.dll` 就加载展示，不存在就不显示，不单独排除 VHD/VHDX；`server` 保留对应插件需求。
- 当前 `server` 尚未接入上述插件，格式实现顺序见 [mkfs 后续格式计划](../mkfs/mkfs.md#9-后续格式计划)。
