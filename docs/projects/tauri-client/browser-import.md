# 浏览器导入协议

本文定义 `tauri-client` 的 `yumedisk://` 浏览器导入主链。网络连接复用、认证和 session 规则见 [网络实现](./network.md)。

## 1. 协议形态与路由

`windows/host-runtime/src/protocol.rs` 解析 `yumedisk://` URI 并读取导入 entry。Tauri 预览只需名称、服务器地址和领盘码，不要求 `consume_url`。冷启动和单实例转发都由 `src-tauri/src/protocol/` 分发动作。当前路由：

| 路由 | 动作 |
|---|---|
| `yumedisk://import-network-disk?entry=<urlencoded entry url>` | 进入浏览器导入预览队列 |
| `yumedisk://network?action=retry-invalid-network-disks` | 向网络恢复 coordinator 提交无效网络盘恢复意图 |
| `yumedisk://diagnostics?action=start` / `stop` | 开始或停止 YDDR 诊断 |

`browser_import_preview/` 只负责导入预览的排队、prepare、confirm 和 dismiss，不解析或分发其他协议动作。缺少参数、未知动作、多余 query、错误 host 或 path 在协议入口拒绝。

## 2. 宿主启动链

1. 进程启动后先解析启动参数
2. 只接受“无参数”或“单个 `yumedisk://...` 参数”两种形态
3. 使用 Windows 命名 mutex 判断是否已有主实例
4. 若已有主实例：
   - 无参数直接退出
   - 带协议参数时，通过命名管道把 URI 投递给主实例后退出
5. 若没有主实例：
   - 当前进程成为主实例
   - 先启动现有隐藏加载与前端启动链
   - 若本次启动带协议参数，后台线程先拉取 `entry`
   - 解析协议路由后，等主窗口 ready 且 `app session` ready 时再展示浏览器导入预览

## 3. entry 字段

当前 `entry` 只解析并进入 `tauri-client` 状态的字段固定为：

- `display_name`
- `server_url`
- `claim_code`

其中：

- `server_url` 只接受 `zydn://host:port` 或 `zydns://host:port`
- path、query、fragment 和 userinfo 不进入当前导入协议
- `server_url` 在宿主入口解析并规范化，后续 connection 复用与普通创建盘流程一致

固定不做：

- 不解析或持久化 `consume_url`
- 不解析或持久化 `entry_url`
- 不解析或持久化 `source_uri`
- 不把浏览器导入回退进现有 network draft 对话框

## 4. 展示与确认链

- browser import preview 有独立宿主状态
- 协议路由把 `import-network-disk` 的 entry URL 交给预览入口，先拉取 entry 再进入 preview 队列
- 只有当前顶层 preview 可见、可交互
- 顶层未确认或未取消前，后续 URI 只允许隐藏排队
- 顶层确认成功后，直接写入网络盘配置并生成正常卡片
- 顶层取消或关闭时，只做 cleanup，不写入任何配置

启动参数解析、Windows 单实例转发和延迟投递行为保持不变：主实例只接受无参数或单个 `yumedisk://` 参数，次实例通过命名管道转发后退出；预览在 app session 与主窗口 ready 后展示，恢复意图在 app session 未 ready 时只暂存一次。更细的准备链、确认链、connection 复用和 cleanup 规则见 [网络实现](./network.md)。
