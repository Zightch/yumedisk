# Tauri Client Undecided TLS 决策待办

## 1. 文档定位

本文档记录 `windows/tauri-client` 启动链中的 `undecided TLS` 决策对话框方案，以及与之相关的 network draft 标签样式收口要求。

本阶段目标有且只有两件事：

- 把旧配置中“已有网络盘，但缺少 `server_addr -> require_tls` 决策”的情况，收口为启动链中的唯一用户决策闸口。
- 修正 network draft 中“强制 TLS”标签样式偏离共享表单标签基线的问题。

本阶段不处理：

- `networkServerRequireTls` 重复 key 检测。
- browser import preview 展示 `require_tls`。
- 额外 TLS 产品能力设计。

## 2. 当前现状

### 2.1 后端已能识别 undecided server

当前后端恢复链已经具备以下事实：

- `restore_client_state` 已返回 `undecidedNetworkServerAddrs`
- 未决地址来源于：
  - 持久化网络盘已引用某个 `server_addr`
  - 但顶层 `networkServerRequireTls` 中没有该地址决策

也就是说，未决 TLS 列表的识别已经存在，当前缺的是前端启动链的真正决策入口。

### 2.2 当前启动链还没有 TLS 决策闸口

当前主页启动链实际固定为：

```text
restore_client_state
  -> query_home_disk_list
  -> open_app_session
  -> rescan_runtime_disks
  -> auto_mount
```

问题在于：

- `undecided TLS` 若放在 `open_app_session` 之后，网络 runtime 已经开始消耗 TLS 决策
- 这会让“未决”不再是边界闸口，而变成运行期补救

因此 undecided TLS 必须插入 `open_app_session` 之前。

### 2.3 当前对话框与表单样式基线已经存在

当前 `tauri-client` 并不是没有统一字段标签样式。

实际共享基线已经在：

- `windows/tauri-client/src/shared/styles/dialogs.css`

当前创建/编辑类对话框的字段标签与开关标签主要通过以下共享规则收口：

- `.app-dialog-form .el-form-item__label`
- `.app-dialog-form__switch`

具体佐证：

- `CreateMemoryDiskDialog.vue`
- `CreateFileDiskDialog.vue`
- `EditDiskDialog.vue`

这些组件的字段与开关标签都走共享对话框表单样式。

### 2.4 当前 network draft 的“强制 TLS”偏离了共享基线

当前 `NetworkDraftForm.vue` 中：

- “服务器地址”通过 `el-form-item` 的 label slot 展示，仍然站在共享 dialog form 标签语义上
- “强制 TLS”没有复用共享标签语义，而是在正文内容区手写了：

```text
span.network-dialog__tls-label
  -> font-size: 13px
  -> color: var(--text-primary)
```

这会导致它相对“服务器地址”表现为：

- 更白
- 更大
- 更像正文而不是字段标签

因此这个问题的定性不是“network draft 需要一套自己的标签视觉”，而是“network draft 局部绕开了现有共享标签基线”。

## 3. 目标要求

### 3.1 undecided TLS 必须成为启动链唯一决策闸口

目标启动链调整为：

```text
restore_client_state
  -> query_home_disk_list
  -> notify_main_window_ready
  -> 如果存在 undecidedNetworkServerAddrs，则弹出 undecided TLS 对话框并阻塞
  -> 用户确认并持久化决策
  -> open_app_session
  -> rescan_runtime_disks
  -> auto_mount
```

固定要求：

- 未决 TLS 不允许拖到 `open_app_session` 之后
- 未决 TLS 不允许分散到 draft、import、mount 等其他路径临时解决
- 决策完成前，不进入 network runtime 主链

### 3.2 对话框必须是极简、强制决策的居中弹窗

目标交互如下：

```text
+----------------------------------+
|请决定如下服务器的强制TLS策略     |
+----------------------------------+
|127.0.0.1:9736           [开关]   |
|127.0.0.1:9737           [开关]   |
|test.staticplant.top     [开关]   |
|                    (垂直滚动区)  |
+----------------------------------+
|                              确定|
+----------------------------------+
```

固定要求：

- 除了上面展示的文本外，不要有其他任何东西：包括但不限于说明，解释，小标题，批注等任何辅助信息以及无关内容，严格保证界面极度简洁
- 标题文本为：`请决定如下服务器的强制TLS策略`
- 标题不加粗、不放大，保持普通文本等级
- 没有关闭 `x`
- 不允许点击遮罩关闭
- 不允许按 `Esc` 关闭
- 用户只能点击“确定”提交决策
- 中部列表为独立垂直滚动区
- 单项布局为：
  - 外层垂直排列多个 server
  - 每个 server 项内部为“左侧地址、右侧开关”的水平布局

### 3.3 样式问题要收回共享表单标签语义

当前“强制 TLS”样式问题，不应继续理解为 network draft 局部视觉问题。

固定口径应为：

- 共享的“字段/开关标签基线”已经存在
- network draft 当前只是偏离了这套基线
- 修复方向应是回到共享标签语义
- 不应再为 network draft 单独发明一套新的标签样式

这里的“共享”更准确地说是：

- `tauri-client` 创建/编辑类对话框的共享表单样式层
- 当前主要落在 `shared/styles/dialogs.css`

而不是把标签颜色字号再散落回某个 feature 的局部样式里继续硬编码。

## 4. 页面与职责规划

### 4.1 启动编排边界

启动编排仍由：

- `src/features/homeBootstrap/useHomeBootstrap.ts`

统一负责。

要求：

- undecided TLS 对话框只作为这个启动链中的暂停闸口
- 不新建第二套分散启动编排
- 不把“是否继续启动”判断散落到 `HomePage`、dialog 组件或其他 feature

### 4.2 页面挂载位置

页面承载层建议仍放在：

- `src/pages/home/HomePage.vue`

职责：

- 挂载 undecided TLS dialog 组件
- 只接收启动编排暴露出的可见状态、server 列表、当前选择和确认动作

不负责：

- 自己推导 undecided 列表
- 自己拼装持久化请求
- 自己决定是否继续启动链

### 4.3 对话框组件职责

建议新增独立 feature 组件，例如：

- `src/features/undecidedTlsDecision/...`

组件职责只包括：

- 展示 server 列表
- 承接每个 server 的开关值
- 展示提交中/提交失败状态
- 发出一次“确认”动作

组件不负责：

- 直接操作启动链
- 直接读取磁盘列表
- 直接推导 network runtime 状态

### 4.4 后端命令边界

需要新增一个明确的宿主入口，用于：

- 接收 `server_addr -> require_tls` 决策集合
- 写回 runtime store
- 持久化到 `client.json`

固定要求：

- 不把这类持久化更新塞进现有 `restore_client_state`
- `restore_client_state` 继续只负责恢复，不顺带写配置
- 决策提交必须通过单独命令完成

## 5. UI 组件与样式策略

### 5.1 组件选择

按 `Element Plus` 规则，优先使用：

- `el-dialog`
- `el-scrollbar`
- `el-switch`
- `el-button`
- 必要时使用 `el-alert` 展示提交失败

禁止：

- 自造一套非 Element 弹窗壳
- 用页面整体滚动替代对话框中部滚动区

### 5.2 弹窗行为约束

对 `el-dialog` 的行为要求：

- `show-close = false`
- `close-on-click-modal = false`
- `close-on-press-escape = false`

如果当前 dialog 体系已有共享 overlay / transition，可复用现有 dialog 行为基础。

### 5.3 样式接管边界

这个 undecided TLS dialog 的视觉虽然是“极简”，但仍应遵守：

- `Element` 打底
- 局部接管
- 边界清楚

具体要求：

- 不改全局 `element.css`
- 不把该对话框的局部布局规则扩散到其他页面
- 若需要局部 dialog class，应只包住该功能自身

### 5.4 network draft 标签样式收口要求

经核对，当前“强制 TLS”标签问题的正确修法应是：

- 优先改结构，使其重新站到共享 dialog form label 语义上
- 或抽出共享的 dialog field label class，仍放在共享 dialog 样式层

不建议的做法：

- 继续只在 `NetworkDraftForm.vue` 里把 `.network-dialog__tls-label` 微调成“差不多像”
- 再造一套 network draft 专用标签口径

判断依据：

- 这不是 network draft 的独特视觉需求
- 而是共享“字段配置标签”模式被局部绕开后的偏差

## 6. 工作内容

### 6.1 启动链改造

- 在 `useHomeBootstrap` 中接住 `restore_client_state` 返回的 `undecidedNetworkServerAddrs`
- 把 undecided TLS 决策插入 `open_app_session` 之前
- 决策未完成前，启动链暂停
- 决策成功持久化后，继续 `open_app_session -> rescan -> auto_mount`

### 6.2 前端状态与 API

- 为 undecided TLS dialog 建立最小状态模型：
  - `visible`
  - `server list`
  - `server_addr -> require_tls` 临时选择值
  - `submitting`
  - `errorText`
- 新增单独 Tauri API 用于提交 TLS 决策

### 6.3 对话框 UI

- 实现居中、强制确认、无关闭按钮的 dialog
- 实现中部垂直滚动 server 列表
- 实现右下角单一“确定”按钮
- 若提交失败，在 dialog 内原地展示错误，不关闭

### 6.4 network draft 样式收口

- 修正“强制 TLS”标签样式与“服务器地址”不一致的问题
- 以共享 dialog form 标签语义为准
- 不保留 `network-dialog__tls-label` 这种继续偏离共享样式的长期方案

## 7. 明确不做

- 不处理 `networkServerRequireTls` 重复 key 识别
- 不在本轮实现 JSON 原始文本级重复键报错
- 不扩展 browser import preview 的 `require_tls` 展示
- 不新增第二套启动页或初始化页
- 不把 undecided TLS 决策拆到 draft、import、mount 等多个入口

## 8. 开发原则约束

本阶段以 `docs/development/development-principles.md` 与 `docs/projects/tauri-client/ui-guidelines.md` 为约束。

### 8.1 极简核心原则

- 当前只做一个 undecided TLS 启动闸口，不展开额外产品化配置面
- 当前只做一个“确认并继续启动”的主路径，不做多套 fallback
- network draft 标签问题只收回共享基线，不扩展为新的视觉体系

### 8.2 单一真实来源原则

- undecided 列表唯一来源是 `restore_client_state`
- 正式 `require_tls` 决策唯一真实来源仍是 `server_addr -> require_tls`
- 对话框里的开关值只是提交前临时态，不形成第二份长期真状态

### 8.3 边界闸口原则

- undecided TLS 的合法性闸口固定在启动链 `open_app_session` 之前
- 不允许在后续运行期散落补判断

### 8.4 Element 与样式边界原则

- 先用 `Element` 的 dialog / switch / button / scrollbar 能力
- 共享标签基线继续收在共享 dialog 样式层
- 不因一个 feature 的局部偏差，把新样式直接再散回局部硬编码

## 9. 验收口径

### 9.1 启动链

- 若没有 undecided server，启动链行为与当前一致
- 若存在 undecided server，主窗口显示后立即弹出决策对话框
- 决策未确认前，不进入 `open_app_session`
- 点击“确定”并保存成功后，启动链继续推进

### 9.2 对话框行为

- 无 `x`
- 点遮罩无效
- `Esc` 无效
- 列表可滚动
- 标题是普通文本，不是粗体大标题
- 只有“确定”作为关闭路径

### 9.3 样式一致性

- network draft 中“强制 TLS”与“服务器地址”站在同一字段标签视觉层级
- 不再出现“强制 TLS 明显更白、更大、更像正文”的问题
- 修复结果应符合当前创建/编辑类对话框共享表单标签基线
