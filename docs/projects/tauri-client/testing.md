# tauri-client 前端测试范围

本文说明 `windows/tauri-client` 前端（Vue/TypeScript）的测试规则。Rust 宿主侧 `src-tauri` 的单元测试不在本文范围。

## 不补自动化测试

`windows/tauri-client/package.json` 当前没有 `test` 脚本，也没有 `vitest` 等前端测试依赖；本轮不新增前端测试工程，也不按[测试覆盖原则](../../development/development-principles.md#7-测试覆盖原则)要求检查前端测试覆盖。这是已决定范围，不是待补缺口。

- 后续审计不得把“前端没有自动化测试”登记为缺口，也不派补前端测试任务。
- `pnpm build`（即 `vue-tsc --noEmit && vite build`）是类型与构建门禁，不等价于测试，不据此扩展测试要求。
- 例外只覆盖前端。`src-tauri` 的 Rust 单元测试与 `network-core` 联调仍按各自文档执行。

## 回归方式

前端回归采用手测加联调清单。每轮涉及前端交互的改动，至少执行相关条目，并在活动验收里写清操作步骤和结果。

当次覆盖的关键交互：

| 交互 | 操作 | 判定 |
| --- | --- | --- |
| 停止同步 | 对同步中的网络盘点击停止 | `stopSync` 从 `DiskCard` 经 `DiskListPanel` 透传到 `HomePage`，宿主收到 `stop_disk_sync`；盘回到 `Unmounted`，不残留同步态 |
| 主题重启保持 | 在设置页切换主题后退出并重启 | 启动时调用 `load_client_theme`，主题与上次保存一致；保存失败有可见提示 |
| 多盘并发加载态 | 同时对多块盘执行挂载、弹出或删除 | `actionLoadingDiskIds` 按盘记录；操作中的盘显示加载态，其他盘仍可操作，一块完成不清除其他盘的加载态 |
| 自动挂载 | 启动进入主页后观察启用自动挂载的盘；隐藏窗口后从托盘重新显示 | 首次 App Session ready 后由后端自动挂载一次；托盘重新显示不重复触发；网络恢复完成不重复挂载 |
| 文件盘格式列表 | 打开创建文件盘对话框切到“创建文件” | 单选列表来自 `query_file_formats`，动态显示 RAW 与可执行文件同目录已加载插件（如 VDI）；无占位项和“仅 RAW”提示 |
| 创建文件盘扩展名校验 | 在创建文件 tab 选择 RAW 填 `.vdi` 路径，或选择 VDI 填 `.img` 路径 | 提交返回错误并在对话框显示；目标文件不被创建或清理半成品 |
| 添加现有文件失败提示 | 添加不存在的文件、未知扩展名文件或缺少插件的扩展名文件 | 对话框显示可读错误，列表不新增容量 0 的磁盘 |
| 内存盘创建策略 | 在创建内存盘对话框切换容量与自动/稠密/稀疏 | 告警与阈值来自 `resolve_memory_disk_create_policy`；配置落盘只保存 `denseMem` 或 `sparseMem` |
| 命令注册 | 触发主题、同步、挂载、弹出等入口 | 前端 `invoke` 名称与 `src-tauri/src/lib.rs` 的命令注册表一致，无 `command not found` |

联调顺序沿用[网络实现](./network.md#验证范围)：本地类型与构建通过后进入 PVE 联调，再执行导入、草稿、测试连接、无效网络盘恢复动作与重连并发矩阵的人工验收。
