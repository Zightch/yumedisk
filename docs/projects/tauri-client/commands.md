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
| 查询主页磁盘 | `query_home_disk_list` | 先统一对账后端与网络状态，再返回主页磁盘快照、已挂载计数和驱动最大盘数（无会话时通过 BackendRust 无会话查询获取，失败为 0） |
| 查询文件格式 | `query_file_formats` | 返回当前已加载的文件盘格式列表：固定内置 `raw` 与 `ImgHost` 已加载插件，含 `name`、`extensions`、`source`、`pluginFile` |
| 打开会话 | `open_app_session` | 打开 `BackendRust` / `AppKernel` 会话并返回 `AppSessionSnapshotDto` |
| 会话 ready | `notify_app_session_ready` | 标记 App Session ready，启动网络恢复协调器，执行一次首次自动挂载，并触发浏览器导入预览投递 |
| 创建内存盘 | `create_memory_disk` | 创建内存盘配置并立即生成内存 `Media` 实例，但不自动挂载 |
| 内存创建策略 | `resolve_memory_disk_create_policy` | 按容量和请求介质返回后端解析的最终介质、稠密告警和告警阈值 |
| 选择文件路径 | `pick_raw_file_path` / `pick_new_raw_file_path` | 打开系统文件选择器，分别返回已有文件或新文件路径 |
| 创建文件盘 | `create_file_disk` / `create_new_file_disk` | 按已有文件或新文件创建文件盘配置；已有文件按扩展名匹配 RAW 或已加载插件，新文件校验扩展名与所选格式一致 |
| 创建网络盘草稿 | `create_network_draft` | 检查端点连接并建立网络盘草稿，返回草稿快照 |
| 网络草稿项 | `add_network_draft_item` / `remove_network_draft_item` | 添加或移除网络盘草稿项 |
| 提交网络草稿 | `submit_network_draft` | 复核并提交草稿项，返回提交结果 |
| 处置网络草稿 | `dispose_network_draft` | 取消草稿并清理其 Auto session |
| 挂载 | `mount_disk` | 请求可携带可选 `repair`（默认 `false`）；本地盘使用 `DiskRuntime` 持有的 `media`（文件盘缺失时通过 `ImgHost::open_existing` 按路径和扩展名重新打开，`repair=true` 时带 `SAFE_REPAIR`），网络盘按已打开的网络会话生成 `NetworkMedia`；随后交给 `BackendRust` 建盘 |
| 拔出 | `eject_disk` | 请求带 `allowCacheBusy`（默认 `false`）；从 `BackendRust` 按 `Discard` 拔出指定磁盘：内存盘保留同一 `media` 并回到 `Unmounted`，文件盘清空 `media`，网络盘丢弃暂存/cache、保留逻辑会话并回到 `Unmounted`；`cache_busy || pending_write_fragments > 0` 且未确认时返回 `disk-cache-busy` |
| 停止同步 | `stop_disk_sync` | 丢弃网络盘剩余同步数据并回到 `Unmounted` |
| 删除 | `delete_disk` | 删除指定磁盘并返回撤销窗口的 `deletionId` |
| 撤销删除 | `undo_delete_disk` | 在撤销窗口内恢复 runtime 并写回配置 |
| 提交删除 | `commit_deleted_disk` | 撤销窗口结束后最终丢弃待提交删除记录 |
| 更新 | `update_disk` | 修改名称、自动挂载、路径等配置；网络盘配置变化时重协商 live compact 档 |
| 重试无效网络盘 | `retry_invalid_network_disks` | 提交所有无效网络盘的后台恢复意图，立即返回，不等待连接结果 |
| 读取主题 | `load_client_theme` | 从 `.yumedisk` 读取持久化主题；未保存时返回 `null` |
| 保存主题 | `save_client_theme` | 保存主题 `mode` / `color`，保留其余客户端配置 |
| 应用版本 | `query_component_versions` | 查询 AppKernel / 驱动（KMDF）版本文本；SCSI 不单独展示 |
| 诊断 | `query_diagnostic_status` / `start_diagnostics` / `stop_diagnostics` | 查询、开始和停止 YDDR 诊断 session |
| 浏览器导入预览 | `query_browser_import_preview_stack` / `dismiss_browser_import_preview` / `confirm_browser_import_preview` | 查询、忽略和确认浏览器导入预览 |
| 主窗口就绪 | `notify_main_window_ready` | 标记主窗口就绪并执行待处理的窗口显示请求 |

前端“测试连接”保持当前行为：通过 `create_network_draft` 完成服务器连接检查并建立草稿，再在草稿上添加网络盘项；不保留单独的命令。

## 返回结构

- 返回固定结构的 DTO，不暴露 Rust 内部结构。
- 错误返回包含 code、message、可选 detail；文件盘打开错误在插件返回非 `Unknown` 状态时附带可选 `imageState`（`clean` / `repairable` / `unrepairable`）。
- UI 文案不直接展示底层错误原文，应映射成用户能理解的提示。
- 主页磁盘项只返回 UI 消费的字段：标识、名称、自动挂载、只读属性、缓存/未落盘状态、状态、无效原因、连接中标记和介质摘要；不返回 `online`、`lifecycleText`、`deviceId` 等未消费字段。
- 文件介质在 `query_home_disk_list` 返回时附带 `fileFormat`：宿主用 `state.img_host.format_for_path(filePath)` 解析格式名（不持久化、不复制扩展名规则），未知格式或查询失败返回 `null`；其他介质类型不包含该字段。
- `delete_disk` 只返回 `deletionId`；删除后固定提供撤销通知，不再返回恒真的 `undoAvailable`。

## 删除命令

- `delete_disk` 在宿主侧先删除 runtime 并立即同步配置，再返回 `deletionId`。
- 内存盘删除后，`Media` 先进入宿主待提交删除区，不在通知显示期内直接释放。
- 文件盘删除后，不进入 `Media` 回收站，不保留打开文件句柄，只保留可撤销的 runtime 记录。
- 撤销期内，`DiskRuntimeStore` 保留已删除盘的文件路径或网络盘键，不能用同一身份新建。前端在撤销请求返回前不会提交删除。
- `undo_delete_disk` 会把 runtime 恢复回列表并重新写回配置。配置写入失败时恢复待删除记录。
- `commit_deleted_disk` 只在撤销窗口结束后调用，用于最终丢弃待提交删除记录，不额外改写配置。

## 创建命令

- 内存盘自动选择稠密/稀疏的规则只由后端实现：`resolve_memory_disk_create_policy` 返回当前容量和请求介质下的 `resolvedMemoryKind`、`denseWarning` 与阈值，供创建对话框显示；实际 `create_memory_disk` 仍由后端解析最终介质。配置只保存 `denseMem` 或 `sparseMem`，不保存 `auto`。
- 文件盘格式由 `ClientState.img_host`（`ImgHost::load_from_exe_dir()`）统一管理：固定内置 `raw` 不加载 `yumedisk-img.raw.dll`，其他格式从可执行文件同目录的 `yumedisk-img.<format>.dll` 动态发现；坏插件跳过并记录 `load_errors()` 到 stderr，不阻塞启动。
- 路径匹配规则：`.img`、`.raw` 或无后缀（含点后无字符）匹配内置 `raw`；其他后缀按已加载插件声明的扩展名匹配，未知后缀不回退 RAW。
- `query_file_formats` 返回固定 `raw` 与已加载插件，前端创建文件盘对话框的单选列表直接消费该结果；除 `raw` 外所有插件一视同仁，包括 VHD/VHDX，不按格式名过滤；不再使用内置格式枚举和 VMDK/VDI/QCOW2 占位项。
- `create_file_disk`（添加已有文件）调用 `ImgHost::open_existing` 探测并打开，读取容量和只读状态后立即释放介质再登记；文件不存在、无匹配格式、插件打开失败、镜像无效、容量不合法等返回 `ApiError`（如 `invalid-file-path`、`file-format-not-found`、`file-format-open-failed`、`invalid-image-file`、`invalid-file-capacity`），不再以容量 0 静默注册。`ImgHost` 打开已有插件镜像时默认不传 `SAFE_REPAIR`，错误保留插件返回的 `image_state`，`file-format-open-failed` / `invalid-image-file` 的 `ApiError.imageState` 与详情附带 `imageState=<unknown|clean|repairable|unrepairable>`。用户手动挂载文件盘时：首次以 `repair=false` 打开，返回 `imageState=repairable` 时前端弹窗询问是否修复并挂载；选择“修复并挂载”后以 `repair=true` 再次调用 `mount_disk`，成功后正常挂载；选择“取消”则不修改镜像、盘保持未挂载、不显示无效、不弹出错误；不可修复或其他错误按原有错误提示处理。`create_file_disk` 添加已有文件仍以 `repair=false` 探测，不自动修复。只读文件盘（`ro=true`）确认修复时仍以只读拒绝写入，界面提示挂载失败且镜像字节不变。
- `create_new_file_disk` 校验所选格式在 `formats()` 中存在且目标路径通过 `ImgHost::format_for_path` 匹配到同一格式，不匹配返回 `file-format-mismatch`；`raw` 在同目录创建临时文件、设置容量，再以禁止覆盖的方式移动到目标路径。其他格式调用 `ImgHost::create_new_plugin` 以 `MUST_CREATE` 创建（目标已存在返回错误，不截断），直接使用返回的容量和只读标记，不再打开一次。插件报错时宿主不按路径删除目标。配置只保存文件路径。
- 挂载、卸载后重新探测、配置恢复和删除前探测统一走 `ImgHost` 的打开/探测入口。配置恢复遇到文件或插件暂时缺失时保留记录为未挂载（容量 0、非只读），等用户挂载时再明确报错；显式添加已有文件失败必须返回错误。
- 插件模块生命周期由 `img_host` 的 `OpenedDisk` / `OtherFmtFileMedia` 保活，tauri-client 不直接接触插件 ABI/加载；插件字节访问走嵌入 ByteIO（数据面直接调用 `read_at`/`write_at`/`fill_range`/`flush`），管理 `resize`/`image_state`/`close` 前先停止所有访问。
- 创建命令成功后只代表配置建立成功；内存盘会立即建立内存 `media`，文件盘只记录配置并在需要时按路径重建。
- `mount_disk` 才是把盘交给 `BackendRust` 并创建系统可见盘的动作。
- `eject_disk` 是显式冷拔：内存盘保留同一份 `media` 以便再次挂载；文件盘清空 `media`，下次挂载按路径重新打开；网络盘按 `Discard` 丢弃 staging 和 cache 后回到 `Unmounted`，保留网络逻辑会话。`has_unflushed_writes(snapshot)` 为真（`cache_busy || pending_write_fragments > 0`）时，前端先弹出缓存警告并要求确认，确认后以 `allowCacheBusy=true` 重试；未确认时后端返回 `disk-cache-busy`。系统弹出另走 `DeviceRemoved`/`Adopt` 路径，见 [网络实现](./network.md)。
- `retry_invalid_network_disks` 只收集当前无效网络盘，不重读配置、不扫描内存盘或文件盘，也不等待自动重连完成。

## 启动与重试流程

- 启动链固定为“`restore_client_state -> query_home_disk_list -> open_app_session -> notify_app_session_ready -> 退出启动覆盖`”。
- `notify_app_session_ready` 由后端启动网络恢复协调器，并执行一次首次自动挂载；首次自动挂载与恢复后的自动挂载共用后端唯一决策/执行入口。
- 前端只消费快照和 `network-runtime-changed` / `app-session-runtime-changed` 事件，不持有自动挂载 pending 列表；托盘重新显示不重复触发自动挂载。
- 网络盘无效恢复链固定为“`retry_invalid_network_disks -> recovery intent -> endpoint 级 Auto auth/open/renegotiate/resume/describe -> 按 auto_mount 自动挂载`”。
- 重试不重复执行 `restore_client_state`，也不重建整个主页。
- Tauri command 只做参数/DTO 转换并调用 `disk` / `network` 领域入口；读写在领域入口统一对账后端与网络状态，不在各命令里重复前置同步。
