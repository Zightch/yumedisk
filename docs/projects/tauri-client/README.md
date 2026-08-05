# tauri-client

这里放 `windows/tauri-client` 自己的 UI、宿主和网络盘实现规则。

## 索引

- [YDDR 框架启动](#yddr-框架启动)
- [浏览器导入协议](#浏览器导入协议)
- [网络实现](./network.md)
- [UI 设计](./ui-design.md)
- [UI 规范](./ui-guidelines.md)
- [Element 覆写约束](./element-overrides.md)

## 边界

- 协议字段和网络时序进入 `docs/protocols/network/`
- `tauri-client` 只收口桌面宿主、UI 和本地 runtime 规则
- 与其他宿主共享的公共介质结构进入 `docs/public/network-media/`

## YDDR 框架启动

Windows 正式产物将 `windows/yddr` 构建出的 `yddr-winapi.dll` 作为字节资源编入 `tauri-client.exe`。主实例通过命名 mutex 确认后、Tauri Builder 启动前，宿主按以下唯一顺序安装诊断框架：

1. 从当前用户家目录解析唯一的 `~/.yumedisk/` 根目录；`client.json`、诊断 DLL和日志根目录都从该入口派生。
2. 比较内嵌 DLL与 `~/.yumedisk/yddr-winapi.dll` 的 SHA-256。
3. hash 相同时直接复用目标文件，不执行写盘；文件缺失或 hash 不同时，在同目录写入临时文件、同步落盘、原子替换并再次校验。
4. 从固定目标路径加载 DLL，完成 ABI 初始化并确认 observer 处于 `Initialized`。
5. 以 `~/.yumedisk/log/` 为日志根目录安装进程唯一的 YDDR manager，并确认 manager 保持 `Stopped`。

当前边界只负责把框架可靠装入进程。未接入设置界面动态开关前，不启动 Process/WinAPI provider，不创建诊断 session，不写诊断日志；关键业务路径 event/snapshot 也不属于这一启动步骤。次实例只向主实例投递协议参数，不部署或加载 DLL。

构建必须使用：

```powershell
pnpm tauri build --no-bundle
```

构建脚本会按 Cargo profile 构建匹配的 `yddr-winapi.dll` 并嵌入最终 EXE。正式联测必须重新核对 EXE 和释放后 DLL的 SHA-256，不能使用旧构建产物。

## 浏览器导入协议

当前 `tauri-client` 已接入固定的协议形态：

```text
yumedisk://import-network-disk?entry=<urlencoded entry url>
```

当前宿主启动链固定为：

1. 进程启动后先解析启动参数
2. 只接受“无参数”或“单个 `yumedisk://...` 参数”两种形态
3. 使用 Windows 命名 mutex 判断是否已有主实例
4. 若已有主实例：
   - 无参数直接退出
   - 带协议参数时，通过命名管道把完整 URI 投递给主实例后退出
5. 若没有主实例：
   - 当前进程成为主实例
   - 先启动现有隐藏加载与前端启动链
   - 若本次启动带协议参数，后台线程先拉取 `entry`
   - 等主窗口 ready 且 `app session` ready 后，再正式展示浏览器导入预览

当前 `entry` 只解析并进入 `tauri-client` 真状态的字段固定为：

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

当前展示与确认链固定为：

- browser import preview 有独立宿主真状态
- 新 URI 先进入 preview 队列
- 只有当前顶层 preview 可见、可交互
- 顶层未确认或未取消前，后续 URI 只允许隐藏排队
- 顶层确认成功后，直接落正式网络盘配置并生成正常卡片
- 顶层取消或关闭时，只做 cleanup，不写入任何配置

更细的准备链、确认链、connection 复用和 cleanup 规则见 [网络实现](./network.md)。
