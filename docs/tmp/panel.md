# panel 子项目草案

## 0. 目标

新增一个 `panel` 子项目，作为 YumeDisk 的控制面 Web 系统，主要解决三类问题：

- 用户 / 管理员登录
- 基于数据库的用户信息、控制面配置、runner、任务、审计管理
- 浏览器到 `tauri-client` 的“一键导入网络盘”闭环

当前方案明确把 `panel` 定位为控制面，不替代现有：

- `gateway`
- `storer`
- `tauri-client`
- `network-core`

也就是说：

- `gateway/storer` 继续负责网络盘协议和数据面
- `tauri-client` 继续负责本机挂载、运行态和客户端持久化
- `panel` 只负责身份、资源、编排、授权、审计和导入入口
- `panel` 使用的数据库只保存用户信息和控制面配置，不保存磁盘介质数据

## 1. 设计定位

### 1.1 `panel` 负责什么

`panel` 负责：

- 用户与管理员身份体系
- 磁盘控制面记录与配置
- runner 注册、配置、分配和健康状态
- 用户创建磁盘后的后台任务编排
- runner 执行结果收束
- 浏览器导入令牌的签发与校验
- 审计日志

### 1.2 `panel` 不负责什么

`panel` 不负责：

- 直接承接 client-gateway wire protocol
- 直接承接 `ReadAt / WriteAt` 数据面
- 把数据库当作磁盘介质或块存储后端
- 替代 `tauri-client` 的本地 `DiskRuntime`
- 替代 `gateway` 的 `auth/session/route` 真源
- 把网络盘导入流程硬塞进当前的 draft 状态机

## 2. 总体结构

建议 `panel` 拆成三个子部分：

- `panel/web`
  - 浏览器前端
- `panel/api`
  - 控制面后端
- `panel/runner`
  - 部署在分布机上的执行代理

整体关系建议如下：

```text
browser(admin/user)
  -> panel/web
  -> panel/api
  -> database(users/config/jobs/audit only)

panel/api
  -> runner registry
  -> job queue
  -> import token service

panel/runner
  -> pull or receive jobs from panel/api
  -> write storer config / start or restart storer / monitor storer
  -> report health and result back to panel/api

tauri-client
  -> gateway/storer data plane
  -> panel/api import preview / consume
```

## 3. 角色模型

建议首版只保留两类角色：

- `admin`
- `user`

### 3.1 `admin` 权限

- 创建、删除、冻结用户
- 创建、配置、禁用 runner
- 查看 runner 心跳、版本、机器信息、任务结果
- 指定某类磁盘可落到哪些 runner
- 查看所有磁盘和任务
- 生成或撤销浏览器导入令牌

### 3.2 `user` 权限

- 登录 `panel`
- 查看自己名下的磁盘
- 创建自己的磁盘
- 删除自己的磁盘
- 获取某块盘的浏览器导入入口
- 查看自己触发的任务结果

硬约束：

- runner 只能由 `admin` 配置
- user 不能直接决定 runner 的真实安装、启动和系统级配置

## 4. `runner` 的定位

`runner` 不是普通 CLI 工具，而是常驻代理进程。

它的职责是：

- 向 `panel/api` 注册自己
- 周期性心跳上报
- 拉取属于自己的任务
- 在本机执行受控的 `storer` 管理动作
- 监控 `storer` 存活与健康状态
- 回传执行结果和运行状态

建议首版 runner 只承接白名单动作：

- 写入或更新 `storer` 配置
- 启动 `storer`
- 停止 `storer`
- 重启 `storer`
- 查询 `storer` 存活状态
- 回传 `storer` 健康状态

首版不要让 runner 承接任意脚本执行，否则控制面会过早变成远程执行平台。

这里的职责边界要收紧：

- 磁盘介质仍然属于 `storer`
- `runner` 只是 `storer` 的配置、拉起和监控代理
- 介质文件的创建 / 打开 / 使用语义仍由 `storer` 自己负责

## 5. 用户建盘主链

用户创建磁盘时，不建议做成“前端发请求后同步 SSH / RPC 执行”。

建议固定为“期望状态 + 后台任务”模型：

1. user 在 `panel/web` 提交建盘请求
2. `panel/api` 校验配额、参数、权限
3. `panel/api` 选择目标 runner，写入磁盘配置记录与 `job`
4. runner 拉取任务并开始执行
5. runner 生成或收敛 `storer` 配置
6. runner 启动或重启 `storer`
7. runner 回报结果、监听地址、导出状态
8. `panel/api` 把磁盘状态标记为 `ready` 或 `failed`

这样做的原因是：

- runner 可能掉线
- `storer` 启动可能耗时
- 失败后需要重试和审计
- 控制面需要有可追踪的状态机

补充边界：

- `panel` 数据库里保存的是“谁拥有这块盘、它应该落到哪个 runner、它应该使用什么配置”
- 真正的磁盘介质仍然由 `storer` 持有和打开
- 不把数据库当作磁盘后端

## 6. 磁盘与导出信息

当前 server 口径里，网络盘的核心导入信息仍然是：

- `server_addr`
- `claim_code`

其中：

- `claim_code` 前 `16` 字符可导出 `disk_id`
- 真实容量、只读属性、`backend_id` 仍以 `SessionDescribe` 为准

因此 `panel` 对磁盘的控制面记录，至少要能持有：

- 盘名
- owner user
- runner
- gateway 地址
- `claim_code`
- 当前状态

注意：

- 这些字段只是控制面记录，不是磁盘介质本体
- `claim_code` 不能明文写日志
- 建议在数据库中做加密存储
- 浏览器 URL 里不要直接带原始 `claim_code`

## 7. 建议的数据模型

首版建议至少有下面几张表：

这些表只承接控制面信息：

- 用户信息
- 权限与配置
- runner 状态
- 任务与审计
- 导入令牌

不承接磁盘块数据或真实介质内容。

### 7.1 `users`

- `id`
- `username`
- `password_hash`
- `role`
- `status`
- `created_at`
- `updated_at`

### 7.2 `runners`

- `id`
- `name`
- `status`
- `labels`
- `host`
- `version`
- `last_heartbeat_at`
- `bootstrap_secret_hash`
- `created_by`
- `created_at`
- `updated_at`

### 7.3 `disks`

- `id`
- `owner_user_id`
- `runner_id`
- `display_name`
- `gateway_addr`
- `claim_code_ciphertext`
- `capacity_bytes`
- `source_read_only`
- `status`
- `created_at`
- `updated_at`

### 7.4 `jobs`

- `id`
- `runner_id`
- `disk_id`
- `job_type`
- `payload_json`
- `status`
- `attempt_count`
- `last_error`
- `created_at`
- `updated_at`

### 7.5 `import_tokens`

- `id`
- `disk_id`
- `issued_by_user_id`
- `token_hash`
- `status`
- `expire_at`
- `consumed_at`
- `consumed_by_client_id`
- `created_at`

### 7.6 `audit_logs`

- `id`
- `actor_user_id`
- `actor_role`
- `action`
- `target_type`
- `target_id`
- `detail_json`
- `created_at`

首版可以先不拆更细的 `job_attempts`、`runner_events`、`disk_snapshots`，等主链跑通后再补。

## 8. API 草案

### 8.1 用户与管理员

- `POST /api/auth/login`
- `POST /api/auth/logout`
- `GET /api/me`
- `GET /api/admin/users`
- `POST /api/admin/users`

### 8.2 runner

- `POST /api/admin/runners`
- `POST /api/admin/runners/{runnerId}/bootstrap`
- `POST /api/runner/register`
- `POST /api/runner/heartbeat`
- `POST /api/runner/jobs/pull`
- `POST /api/runner/jobs/{jobId}/complete`
- `POST /api/runner/jobs/{jobId}/fail`

### 8.3 磁盘

- `GET /api/disks`
- `POST /api/disks`
- `GET /api/disks/{diskId}`
- `DELETE /api/disks/{diskId}`

### 8.4 浏览器导入

- `POST /api/disks/{diskId}/import-tokens`
- `GET /api/import-tokens/{token}/preview`
- `POST /api/import-tokens/{token}/consume`
- `POST /api/import-tokens/{token}/revoke`

这里的 `preview / consume` 要分开，不建议一步到位直接消费。

## 9. 浏览器一键导入

## 9.1 目标口径

浏览器导入是单独流程，不和当前网络盘 draft 混在一起。

这条链只解决：

- 单盘导入
- 浏览器回调到本机客户端
- 客户端弹出确认对话框
- 用户确认后直接加入列表

它不解决：

- 多盘暂存
- draft 列表编辑
- 批量提交

### 9.2 为什么不复用 draft

当前 draft 更适合手工录入：

- 用户自己填服务器地址
- 用户自己填领盘码
- 可以多次添加到同一 draft
- 可以删除某个临时项再继续编辑

而浏览器导入的本质是：

- 外部已经给出目标单盘
- 本机只需要验证、展示、确认、落盘

如果把它混进 draft，会带来额外问题：

- callback 还要先创建 draft
- 单盘导入也要进入多项列表语义
- 取消导入和 draft dispose 会互相污染

因此这里单独建一条 `browser import` 状态机更干净。

## 9.3 回调方式

当前口径改为走系统自定义协议 `yumedisk://`，不再走本地 `localhost` 回调。

建议形态：

```text
panel/web
  -> browser open
  -> yumedisk://import-network-disk?entry=https%3A%2F%2Fpanel.example.com%2Fapi%2Fbrowser-import%2Fentry%3Ftoken%3D...
  -> Windows protocol dispatch
  -> tauri-client
```

这样选的原因：

- 不占用本地网络端口，没有端口冲突和防火墙语义
- 冷启动时可以直接由系统拉起 `tauri-client`
- 浏览器导入入口更接近正式产品形态
- 协议层只承接一个自包含入口链接，客户端不需要预先知道 panel API 路由规则
- 入口链接里仍然不暴露 `claim_code`

约束：

- 协议里只承接一个自包含的 `entry` 链接
- 协议触发只进入待确认导入态，不能直接完成“导入成功”
- `panel` 不负责协议注册；协议注册与回收属于客户端安装层职责

这里建议把 `entry` 参数定义为一次性导入入口链接，例如：

- `https://panel.example.com/api/browser-import/entry?token=...`
- `https://panel.example.com:8443/api/browser-import/entry?token=...`

客户端收到后先对该链接执行预览请求，再根据响应里的消费信息继续确认链路。

建议 `entry` 的预览响应至少包含：

- `display_name`
- `server_addr`
- `claim_code`
- `consume_url`

这样协议层不必再拆出 `panel` 地址和 token 两个参数，也不必把固定 API 规则硬编码到客户端里。

### 9.3.1 协议注册与回收

`yumedisk://` 协议采用常驻注册表方案，而不是运行时临时注册。

职责边界建议固定为：

- 安装器负责写入协议注册表项
- 卸载器负责回收协议注册表项
- `tauri-client` 运行时只负责消费传入的 URI，不负责动态注册/反注册

建议首版以当前用户级注册为主，例如 `HKCU\\Software\\Classes\\yumedisk`，避免把协议注册强绑定到管理员权限。

协议命令建议固定指向：

```text
tauri-client.exe "%1"
```

这样可以让系统在浏览器打开 `yumedisk://...` 时，把完整 URI 作为启动参数传给客户端。

### 9.3.2 冷启动与热启动

协议常驻注册后，浏览器导入会出现两条启动路径：

- 冷启动
  - `tauri-client` 未运行
  - 系统根据协议注册直接拉起 `tauri-client`
  - 客户端从启动参数读取 `yumedisk://...`
- 热启动
  - `tauri-client` 已运行
  - 系统仍会先拉起第二个进程
  - 第二个进程负责把 URI 转交给已运行实例，然后退出
  - 已运行实例继续沿用当前唤醒主窗口逻辑，并消费 URI

这里要明确一点：

- 协议常驻注册并不意味着已运行实例会原地收到浏览器调用
- 热启动场景仍然需要一条“第二进程 -> 第一进程”的 payload handoff 通道

### 9.3.3 失败路线

如果协议没有注册、客户端未安装，或者协议命令已损坏，浏览器打开 `yumedisk://...` 时会直接走系统失败路线。

这类失败不由 `tauri-client` 在本机兜底，因为应用本身并未被成功拉起。

因此控制面口径建议收成：

- `panel/web` 发起导入时默认走协议
- 如果浏览器侧发现协议打开失败，应提示用户检查客户端是否已安装
- 不再为导入入口额外维护本地 `localhost` 回调兜底链

## 9.4 token 设计

导入链接里不要直接出现原始 `claim_code`。

建议 `panel` 生成一次性 `import token`，并通过 `entry` 链接承接，要求：

- 只对应一块盘
- 短 TTL，当前先固定按 `30s` 收
- 单次确认消费
- 可撤销

这样可以避免：

- 浏览器历史记录直接泄漏 `claim_code`
- 代理日志记录原始领盘码
- 用户把长期有效的原始导入材料暴露在 URL 中

补充约束：

- `entry` 必须是一次性导入入口链接，且内部自带 token
- 客户端必须先做 `entry` 格式校验和规范化
- 正式环境建议只接受 `https` 入口链接；本地测试可临时接受 `http://127.0.0.1:...`
- `30s` 内未完成导入，或过期后再次导入，请求必须失败并要求用户重新发起
- token 一旦被消费，系统中就不再保留其映射
- 过期与已消费在接口语义上统一视为“当前系统中不存在该 token 映射”，统一返回 `404`

## 9.5 客户端导入状态机

建议 `tauri-client` 新增独立导入状态，而不是复用 draft。

建议状态如下：

```text
idle
  -> pending_token
  -> preview_loading
  -> preview_ready
  -> confirming
  -> completed

idle
  -> pending_token
  -> preview_loading
  -> failed
```

其中：

- `pending_token`
  - 已收到浏览器回调，但还没开始取预览
- `preview_loading`
  - 正在向 `panel/api` 和 `gateway` 做校验
- `preview_ready`
  - 已拿到对话框所需信息，等待用户确认
- `confirming`
  - 用户已确认，正在写入本地列表并消费 token

## 9.6 导入主链

建议主链如下：

1. user 在 `panel/web` 点击“导入到客户端”
2. `panel/api` 生成一次性 `import token`
3. 浏览器打开 `yumedisk://import-network-disk?entry=https%3A%2F%2Fpanel.example.com%2Fapi%2Fbrowser-import%2Fentry%3Ftoken%3D...`
4. `tauri-client` 在冷启动或热启动 handoff 后收到 `entry`
5. `tauri-client` 对 `entry` 发起预览请求，拿到 `server_addr + claim_code + display_name + consume_url`
6. `tauri-client` 依据预览结果，真实执行：
   - connect
   - auth
   - session open
   - `SessionDescribe`
7. `tauri-client` 做唯一性检查：
   - `(server_addr, remote_disk_id)`
   - `(server_addr, remote_backend_id)`
8. `tauri-client` 弹出独立确认对话框
9. 对话框展示单盘信息
10. 用户确认后：
   - `tauri-client` 调用 `consume_url`
   - 直接写入 `DiskRuntime` 和客户端配置
   - 触发一次网络盘重扫
11. 导入完成

如果用户取消：

- 不写入本地列表
- token 保持未消费，直到过期或被显式撤销

## 9.7 对话框展示口径

浏览器导入确认对话框只展示单盘信息，至少包含：

- 服务器地址
- 领盘码
- 磁盘名称
- 容量
- 是否只读

其中字段来源建议分成两类：

- 来自 `entry preview`
  - `display_name`
  - `server_addr`
  - `claim_code`
  - `consume_url`
- 来自真实 `SessionDescribe`
  - `capacity_bytes`
  - `read_only`
  - `remote_disk_id`
  - `remote_backend_id`

也就是说，展示前必须经过真实网络校验，不能只信浏览器传来的展示数据。

## 9.8 与当前 `tauri-client` 的关系

浏览器导入不复用 draft 状态机，但底层能力应尽量复用现有实现：

- 服务器地址校验
- `claim_code` 校验
- `connect / auth / open / describe`
- `(server_addr, remote_disk_id)` 唯一性检查
- `(server_addr, remote_backend_id)` 唯一性检查
- `DiskRuntime` 插入与客户端配置持久化

不复用的部分：

- `draft_id`
- draft 列表
- draft dialog 的增删改交互
- draft dispose cleanup

## 10. 建议的 `tauri-client` 代码落点

首版大致可以新增以下几层：

- `src-tauri/src/state/browser_import/`
  - 持有当前待确认导入态
- `src-tauri/src/browser_import/`
  - `yumedisk://` URI 解析
  - 第二进程到主实例的 URI handoff
  - `entry` 链接校验与规范化
  - preview / confirm / cancel 流程
- `src-tauri/src/commands/browser_import.rs`
  - 前端确认对话框的 command 薄桥接
- `src/features/browserImport/`
  - 独立确认对话框

建议新增 command：

- `query_pending_browser_import`
- `confirm_pending_browser_import`
- `cancel_pending_browser_import`

## 11. 安全约束

首版至少要满足下面这些安全约束：

- `claim_code` 不出现在浏览器 URL
- `claim_code` 不写入 access log 和审计日志正文
- 协议 URI 里只出现 `entry` 链接，不出现原始 `claim_code`
- 协议触发只进入“待确认”，不能直接把盘加进本地列表
- token 必须短期有效、可撤销、可消费
- `entry` 链接必须经过客户端校验与规范化，避免把任意畸形地址直接带入 HTTP 请求
- 确认前必须走真实 `gateway auth + SessionDescribe`
- 确认时必须再次做唯一性检查

## 12. MVP 范围

建议首版只做下面这些内容：

1. `panel/api` 登录、用户、runner、磁盘、任务、导入 token
2. `panel/web` 登录页、磁盘列表页、磁盘创建页、导入按钮
3. `panel/runner` 注册、心跳、配置 `storer`、启动 `storer`、监控 `storer`
4. `tauri-client` `yumedisk://` 协议接入与冷热启动 handoff
5. `tauri-client` 独立导入确认对话框
6. 用户确认后直接把网络盘加入本地列表

首版先不做：

- 多 runner 调度优化
- 自动迁移
- 多副本
- locator
- 浏览器直接登录 `tauri-client`
- 与现有 draft 的统一抽象

## 13. 当前结论

当前 `panel` 最合适的角色是：

- 一个面向用户 / 管理员的控制面系统
- 一个面向分布机的 runner 编排中心
- 一个面向 `tauri-client` 的导入入口提供者

浏览器一键导入这条链，当前应明确收成：

- 单盘
- 单独流程
- `yumedisk://` 协议入口
- 独立确认对话框
- 用户确认后直接入列表
- 不进入 draft

这是目前最干净、最容易落地，也最不容易把现有 `tauri-client` 网络状态机搅乱的方案。
