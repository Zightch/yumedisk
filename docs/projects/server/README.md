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
- `server/internal/imgplugin`：文件镜像格式插件加载（纯 Go purego，保持 `CGO_ENABLED=0`）、ABI 2 校验、格式/扩展名解析、`ImageState` 与 `OpenError{status, image_state}` 回报、插件后端与状态码映射；打开已有镜像不自动带 `SAFE_REPAIR`；不支持的 32 位 ARM 平台编译为 raw-only stub。
- `server/internal/storage`：文件、mmap 与内存后端，以及读写并发门控和可注入 handle 的 `NewWithHandle`。
- `server/internal/storer`：本地 backend、`rw`/`ro` 导出、storer 与 whole 运行时；`session` 子目录
  放会话服务，`gateway` 子目录放 local adapter、共享 `SessionDataPlane` 和 storer 侧 link。
- `server/internal/gateway`：gateway 运行时；`client` 子目录放 client-facing 认证、会话代理、连接
  和 notice，`storer` 子目录放 route 注册、gateway-storer 链路与 RPC。
- `server/internal/route`、`server/internal/heartbeat`：route 注册表和共享连接看门狗。

## 适用范围

- 协议字段和 wire 语义进入 `docs/protocols/network/`
- 本目录只描述 gateway、storer、whole 的实现说明和内部状态范围

## 磁盘格式

- `server` 已接入 `mkfs` 第一方格式插件能力，支持 `yumedisk-img.vdi`、`yumedisk-img.vmdk`、`yumedisk-img.qcow2` 以及任意符合 ABI 的第三方插件；插件放在 `storer` 可执行文件同目录，按 `yumedisk-img.<format>.dll/.so` 发现。
- `raw` 是 server 内置能力，支持现有 mmap 尝试与失败回退；server 从不加载 `raw` 插件文件（任意大小写变体）。
- `auto` 是保留格式名，`mkfs`、`windows/img-host` 和 `server` 均跳过任意大小写组合的 `yumedisk-img.auto` 插件；自动选择只由配置省略、空值或 `AUTO` 触发。
- 配置文件新增 `storage_file_format`（模板为 `"AUTO"`），仅在文件盘生效，`ram_size` 模式忽略；显式格式名按 mkfs 规则规范化并忽略路径扩展名。文件盘不自动创建文件和目录，缺失直接启动失败。
- 插件加载使用纯 Go `github.com/ebitengine/purego`，保持 `CGO_ENABLED=0`；支持 `linux/amd64`、`linux/arm64`、`windows/amd64`。`linux/arm`/`linux/arm_hf` 使用 stub，仅支持内置 `raw` 与内存盘。
- `mkfs` 后续格式实现顺序见 [mkfs 后续格式计划](../mkfs/mkfs.md#9-后续格式计划)。
