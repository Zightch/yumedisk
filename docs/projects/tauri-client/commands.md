# Tauri 命令接口

本文记录 `tauri-client` 前端与宿主之间的命令接口。UI 设计、状态模型和验收基线见
[UI 设计](./ui-design.md)；网络盘命令背后的连接与恢复流程见
[网络实现](./network.md)。

## 命令表

下表按 `windows/tauri-client/src-tauri/src/lib.rs` 的
`invoke_handler` 当前注册项列出命令名与能力；命令名与 Rust 函数名一致，没有额外重命名。

| 能力 | 命令 | 说明 |
|---|---|---|
| 恢复配置 | `restore_client_state` | 从 `.yumedisk` 恢复客户端配置和 `DiskRuntime` 列表 |
| 查询主页磁盘 | `query_home_disk_list` | 获取当前主页需要的运行时磁盘快照 |
| 查询托管磁盘 | `query_managed_disks` | 获取宿主 Backend 当前托管的磁盘快照 |
| 打开会话 | `open_app_session` | 打开 `BackendRust` / `AppKernel` 会话并返回 `AppSessionSnapshotDto` |
| 会话 ready | `notify_app_session_ready` | 标记 App Session ready，触发网络恢复和浏览器导入预览投递 |
| 创建内存盘 | `create_memory_disk` | 创建内存盘配置并立即生成内存 `Media` 实例，但不自动挂载 |
| 选择文件路径 | `pick_raw_file_path` / `pick_new_raw_file_path` | 打开系统文件选择器，分别返回已有文件或新文件路径 |
| 创建文件盘 | `create_file_disk` / `create_new_file_disk` | 按已有文件或新文件创建 RAW 文件盘配置 |
| 创建网络盘草稿 | `create_network_draft` | 建立网络盘草稿并返回草稿快照 |
| 网络草稿项 | `add_network_draft_item` / `remove_network_draft_item` | 添加或移除网络盘草稿项 |
| 测试网络连接 | `test_network_connection` | 对草稿服务器地址做一次 endpoint 连接检查 |
| 提交网络草稿 | `submit_network_draft` | 复核并提交草稿项，返回提交结果 |
| 处置网络草稿 | `dispose_network_draft` | 取消草稿并清理其 Auto session |
| 挂载 | `mount_disk` | 本地盘使用 `DiskRuntime` 持有的 `media`（文件盘缺失时按路径重新打开），网络盘按已打开的网络会话生成 `NetworkMedia`；随后交给 `BackendRust` 建盘 |
| 拔出 | `eject_disk` | 从 `BackendRust` 拔出指定磁盘；内存盘回收 `media`，文件盘清空 `media`，网络盘丢弃未写回数据并回到 `Unmounted` |
| 停止同步 | `stop_disk_sync` | 丢弃网络盘剩余同步数据并回到 `Unmounted` |
| 删除 | `delete_disk` | 删除指定磁盘并返回短暂撤销窗口的 `deletionId` |
| 撤销删除 | `undo_delete_disk` | 在撤销窗口内恢复 runtime 并写回配置 |
| 提交删除 | `commit_deleted_disk` | 撤销窗口结束后最终丢弃待提交删除记录 |
| 更新 | `update_disk` | 修改名称、自动挂载、路径等配置 |
| 重试无效网络盘 | `retry_invalid_network_disks` | 提交所有无效网络盘的后台恢复意图，立即返回，不等待连接结果 |
| 读取主题 | `load_client_theme` | 从 `.yumedisk` 读取持久化主题；未保存时返回 `null` |
| 保存主题 | `save_client_theme` | 保存主题 `mode` / `color`，保留其余客户端配置 |
| 后端默认值 | `query_backend_defaults` | 查询默认 `SessionConfig`、`DiskParams` 模板和自动模式选择稠密内存盘的上限 `max_dense_memory_bytes` |
| 会话配置 | `query_app_session_config` | 查询当前 App Session 配置 |
| 应用版本 | `query_component_versions` | 查询 AppKernel / 驱动（KMDF）版本文本；SCSI 不单独展示 |
| 诊断 | `query_diagnostic_status` / `start_diagnostics` / `stop_diagnostics` | 查询、开始和停止 YDDR 诊断 session |
| 浏览器导入预览 | `query_browser_import_preview_stack` / `dismiss_browser_import_preview` / `confirm_browser_import_preview` | 查询、忽略和确认浏览器导入预览 |
| 主窗口就绪 | `notify_main_window_ready` | 标记主窗口就绪并执行待处理的窗口显示请求 |

## 返回结构

- 返回固定结构的 DTO，不暴露 Rust 内部结构。
- 错误返回包含 code、message、可选 detail。
- UI 文案不直接展示底层错误原文，应映射成用户能理解的提示。

## 删除命令

- `delete_disk` 在宿主侧先删除 runtime 并立即同步配置，再返回 `deletionId`。
- 内存盘删除后，`Media` 先进入宿主待提交删除区，不在通知显示期内直接释放。
- 文件盘删除后，不进入 `Media` 回收站，不保留打开文件句柄，只保留可撤销的 runtime 记录。
- `undo_delete_disk` 会把 runtime 恢复回列表并重新写回配置。
- `commit_deleted_disk` 只在撤销窗口结束后调用，用于最终丢弃待提交删除记录，不额外改写配置。

## 创建命令

- `create_memory_disk` 不接收 `auto` 作为最终介质类型。
- 内存盘创建请求必须在前端 feature 或 Tauri command 入口处把自动策略解析为 `denseMem` / `sparseMem`。
- 文件盘当前只提交文件路径，介质固定为 `RawFileMedia`。
- 文件盘当前只支持 RAW；VMDK / VHD / VHDX / VDI / QCOW2 不在当前创建请求和 UI 选项中。
- 创建命令成功后只代表配置建立成功；内存盘会立即建立内存 `media`，文件盘只记录配置并在需要时按路径重建。
- `mount_disk` 才是把盘交给 `BackendRust` 并创建系统可见盘的动作。
- `eject_disk` 后，内存盘会回收同一份 `media`；文件盘会清空 `media`，下次挂载按路径重新打开；网络盘按冷拔丢弃 staging 和 cache 后回到 `Unmounted`，保留网络逻辑会话。
- `retry_invalid_network_disks` 只收集当前无效网络盘，不重读配置、不扫描内存盘或文件盘，也不等待自动重连完成。

## 启动与重试流程

- 启动链固定为“`restore_client_state -> query_home_disk_list -> open_app_session -> notify_app_session_ready -> 网络盘恢复协调器 -> 退出启动覆盖 -> 自动挂载`”。
- 网络盘无效恢复链固定为“`retry_invalid_network_disks -> recovery intent -> endpoint 级 Auto auth/open/renegotiate/resume/describe -> 按配置自动挂载`”。
- 重试不重复执行 `restore_client_state`，也不重建整个主页。
