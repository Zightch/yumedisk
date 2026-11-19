# 组件地图

## 1. 驱动与数据面

- `YumeDiskKMDF`
  - App 可见控制入口
  - 单会话
  - watchdog
  - direct-I/O slot transport
  - miniport 代理
- `YumeDiskSCSI`
  - Storport miniport
  - 系统可见磁盘暴露
  - per-target read/write queue
  - READ/WRITE SRB completion
  - denseMem 直通：持有 App 共享 section 的锁定视图，直接读写介质（唯一例外，见 project-scope 3.5.1）
- `AppKernel`
  - 用户态数据面内核
  - per-disk workers
  - slot 预投
  - `READ_BATCH`
  - `WRITE_BATCH` / `WRITE_ACK_BATCH`

## 2. 宿主

- `BackendRust`
  - Rust 宿主运行时
  - 直接承接 `AppKernel`
  - 管理 `Media`、`DiskRuntime` 和事件轮询
- `network-core`
  - 连接、认证、会话、重连和 transport
  - 由 `rust-cli` 与 `tauri-client` 共用
- `host-media`
  - `NetworkMedia` 与 `RawFileMedia` 的唯一实现
  - cache、网络会话和宿主诊断只通过构造参数注入
  - 由 `rust-cli` 与 `tauri-client` 共用
- `tauri-client`
  - 桌面客户端
  - 承接配置恢复、UI、创建/挂载/拔出/删除
- `rust-cli`
  - 最小命令行验证入口
  - YDDR 诊断 session 与旁置 WinAPI observer 联调宿主

## 3. 诊断

- `yddr`
  - 通用诊断 schema、动态 session、产品运行时事件、有界日志 store 和停止阶段元数据保留区
  - 进程唯一 incident coordinator、统一事故 ID、5 秒增强窗口、异步 start/final/session-final snapshot 和事故 summary
  - 进程资源与 recorder 自观测、协作式 allocation sampling，以及不挂起业务线程的事件栈采集
  - 模块 load/unload、隐私化 build/PDB identity、统一 stack/module 字典和离线 module/RVA/符号解析
  - provider 有界生命周期、WinAPI 覆盖报告、snapshot provider registry 与可恢复日志读取
- `yddr-winapi.dll`
  - 同进程 Windows API observer
  - 分域非阻塞 hook、调用栈、pending/completion correlation、产品 incident 激活桥和可审计 import/dynamic coverage registry
- `BackendRust` / `network-core` / `cache` 诊断快照
  - 各组件只导出弱引用、`try_lock`、数字化的中立状态，不反向依赖 YDDR
  - `rust-cli` 负责注册 snapshot、映射 transport/session/cache/drop 触发，并保证 final snapshot 先于宿主对象销毁

## 4. 共享组件与工具

- `compact`
  - Rust 与 Go 数据面压缩模块
  - wire format、版本选择、点对点基准座子
  - `network-core` 与 `server` 已接入版本 `1` / `2` / `3` 的编解码
- `cache`
  - 网络盘块缓存 crate
  - 由 `rust-cli` 与 `tauri-client` 通过 `host-media` 的 `NetworkMedia` 使用
- `mkfs`
  - 纯 `C` 离线镜像格式化工具
  - 不参与运行期介质面

## 5. 运行链

```text
tauri-client
  -> BackendRust
  -> AppKernel
  -> YumeDiskKMDF
  -> YumeDiskSCSI
  -> Windows storage stack
```
