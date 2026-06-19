# tauri-client 浏览器导入确认链 Todo

## 目标要求

- 在 `tauri-client` 现有 `yumedisk://import-network-disk?entry=...` 预览能力基础上，新增“确认后落正式网络盘配置并接管已打开会话”的闭环。
- `X` 和 `取消` 只负责关闭当前预览，不写入任何配置，不保留任何后续状态。
- `确认` 不再只关闭对话框，而是复用当前预览准备阶段已经取得的连接、认证结果、会话和元数据，直接落正式网络盘卡片。
- 正式落地后，首页应直接出现一个正常的网络盘卡片，状态为 `未挂载`，不再经过临时 draft 卡片或“导入中占位卡片”。
- 预览对话框在准备阶段需要展示：
  - 显示名称
  - 服务器地址
  - 领盘码
  - 容量
  - 是否只读
- 其中前 3 项在 `entry` 返回后立即可见；容量和是否只读在准备完成前显示 `获取中...`。
- `确认` 按钮在准备阶段保持 `loading + disabled`；只有连接、认证、打开会话、元数据获取全部成功后才恢复可点。
- 如果准备阶段任一环节失败，对话框保留，并展示一条简短错误信息；此时 `确认` 保持不可点，用户只能关闭当前项。
- 如果在当前顶层预览仍处于准备阶段时收到新的 URI，新项只解析 `entry` 并排入隐藏队列，不立刻展示；必须等当前顶层被确认或取消后，再放出下一项并开始它自己的准备流程。

## 当前现状

- 当前 `browser import preview` 已经具备：
  - 协议冷启动 / 热启动接入
  - `entry` 拉取
  - 多 URI 堆叠展示
  - 只读预览对话框
- 当前预览状态仅保存：
  - `display_name`
  - `server_addr`
  - `claim_code`
- 当前 `确认` 与 `取消` 语义完全相同，都是直接关闭当前顶层预览。
- 当前网络盘正式创建链仍然只服务于“创建网络盘对话框 + draft”路径：
  - 先 `create_network_draft`
  - 再 `add_network_draft_item`
  - 最后 `submit_network_draft`
- 现有 draft 结构强绑定“一个 draft 对应一个 server_addr”，并不适合直接承接浏览器导入预览栈。
- 现有正式网络盘 `DiskRuntime::new_network(...)` 需要完整的：
  - `server_addr`
  - `remote_disk_id`
  - `auth_material`
  - `capacity_bytes`
  - `source_read_only`
  这些字段只有在 `auth + open_session + describe_session` 成功后才具备。
- 当前首页卡片数据源来自正式 `runtimeDisks`，还没有“准备中网络盘卡片”这类临时状态层。

## 工作内容

1. 重构 `browser import preview` 状态模型，把“预览项”和“已准备项”分开：
   - 预览入队后先只有 `display_name / server_addr / claim_code`
   - 顶层开始准备时再补入 `capacity_bytes / read_only / prepare_phase / error_text`
   - 当前顶层准备未结束时，后续 URI 只能进入隐藏队列，不得立即开第二条准备链
2. 在 host 侧新增浏览器导入准备流程：
   - `ensure_connection(server_addr)`
   - `authenticate(claim_code)`
   - `open_session`
   - `describe_session`
   - 成功后把元数据回填到当前顶层预览
   - 失败后只写回简短错误，不自动关闭
3. `ensure_connection(server_addr)` 明确收口为：
   - 先尝试复用当前 `NetworkClientState` 中同 `server_addr` 的可用 connection
   - 如果没有可用 connection，才新建 tcp / hello / transport / connection
   - 如果 map 中已有 entry 但底层连接已失效，应替换为新连接，而不是误判为可复用
4. 为当前顶层预览新增“准备阶段 UI”：
   - 容量 / 是否只读字段
   - `获取中...` 展示
   - `确认` loading 态
   - 失败信息展示
5. 新增“确认后直接提交正式网络盘”的独立命令链，不复用现有 draft UI：
   - 只允许确认当前顶层且已准备完成的预览
   - 复用准备阶段已获得的 `session / metadata / auth_material`
   - 做唯一性检查
   - 写入正式 `DiskRuntime`
   - 保存 client state
   - 接管到 `opened_sessions`
   - 触发网络运行态重扫
   - 成功后关闭当前预览，并放出下一条隐藏队列项
6. 为关闭 / 取消路径补 cleanup：
   - 如果当前顶层仍在准备中，标记取消并在异步阶段收尾后 cleanup
   - 如果当前顶层已经持有临时 session，则关闭 session
   - 最后对对应 `server_addr` 做 `cleanup_connection_if_idle`
7. 为准备链和确认链补测试：
   - 同 server 复用 connection
   - connection 已失效时重建
   - 准备成功后确认落正式卡片
   - 准备失败后确认不可点
   - 顶层准备中收到新 URI 时只隐藏排队，不立即展示
   - 关闭当前项后下一项才放出并开始准备
8. 完成实现后，补同步正式文档与进度归档：
   - `docs/projects/tauri-client/` 中与浏览器导入、网络盘创建链、单实例协议行为相关文档
   - `docs/progress/` 当日归档

## 开发原则约束

- 严格遵循 `docs/development/development-principles.md`：
  - 不把浏览器导入确认硬塞回现有 draft UI
  - 不为未来批量导入、批量确认、多并发 server 准备提前做平台化结构
  - 先收最小可验证闭环：单顶层准备、隐藏队列串行放出、确认后直接落正式网络盘
- 严格遵循 `docs/rules/ui/element-plus-rules.md` 和 `docs/projects/tauri-client/ui-guidelines.md`：
  - 继续以 `Element Plus` 作为弹层和按钮语义底座
  - 浏览器导入对话框只做局部样式接管，不自造新弹窗机制
- 严格遵循单一真实来源原则：
  - 正式网络盘状态仍以 `DiskRuntimeStore` 为真源
  - 预览准备阶段状态只存在于 `browser import preview` host 状态中
  - 不引入“半正式 runtime + 补全更新”的双状态结构
- 严格遵循边界闸口原则：
  - `entry` 只负责取得预览基础信息
  - `ensure_connection / auth / open_session / describe_session` 统一收在浏览器导入准备链入口
  - 正式写配置只允许从“已准备成功的当前顶层预览”入口进入
- 对连接复用的固定口径：
  - 只按 `server_addr` 复用 connection
  - 复用前必须验证当前 connection 可用
  - cleanup 只在空闲时释放，不得误伤已被其他运行态或会话占用的连接
