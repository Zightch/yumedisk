# Tauri Client TLS 待办

## 1. 文档定位

本文档记录 `windows/tauri-client` 接入 `network-core require_tls` 的当前现状、目标要求、工作内容和开发原则约束。

本阶段解决的是 `tauri-client` 自己的网络盘创建、浏览器导入、持久化与运行时一致性，不是重新设计 `network-core` TLS，也不是继续扩展 `gateway-storer`。

当前目标只覆盖：

```text
tauri-client
  -> draft / import 输入
  -> server_addr 级 require_tls 决策
  -> 持久化
  -> restore / rescan / reconnect / mount 前取 live session
```

## 2. 当前现状

### 2.1 `network-core` 已支持 `require_tls`

当前共享 `network-core` 已支持：

- `require_tls` 连接级开关。
- 默认值为 `true`。
- server 在 Hello 声明 `tls: true` 时，无论 `require_tls` 是否关闭，客户端都会继续 TLS，不允许降级明文。
- client 侧 TLS 使用系统 CA 池。

也就是说，`tauri-client` 现在缺的不是底层能力，而是把这个能力正确接入自己的真状态、UI 和持久化链路。

### 2.2 `tauri-client` 当前还没有 `require_tls`

当前 `tauri-client` 里，以下层面都还没有 `require_tls`：

- 前端表单模型
- Tauri command DTO
- draft 真状态
- browser import preview 解析
- `DiskRuntime`
- 持久化配置
- restore / rescan / reconnect 的连接获取

当前创建网络盘对话框里只有：

- `server_addr`
- `disk_name`
- `claim_code`

没有 TLS 开关。浏览器导入当前也只解析：

- `display_name`
- `server_addr`
- `claim_code`

这些字段当前都不是直接从外层 `yumedisk://...` URL 参数里取，而是固定走：

```text
yumedisk://import-network-disk?entry=<urlencoded entry url>
  -> 请求 entry URL
  -> 解析返回 JSON
```

也就是说，当前 browser import 的业务字段来源是 `entry` URL 返回的 JSON。

### 2.3 当前连接和运行时都按 `server_addr` 收口

当前 `tauri-client` 的一些关键事实已经固定按 `server_addr` 收口：

- connection pool 按 `server_addr` 建连与复用
- draft 按 `server_addr` 绑定 connection
- opened session 的上层归属与 rescan 分组按 `server_addr`
- 网络盘持久化记录里保存 `server_addr`

这意味着同一个 `server_addr` 不能同时存在两套冲突的 TLS 决策。否则同一地址的 draft、import、restore、rescan 和连接复用都会出现语义分叉。

### 2.4 当前“测试连接”不是独立明细链

当前创建网络盘里的“测试连接”并不是一个单纯的前端探测动作，而是直接进入 `create_network_draft(...)`，也就是会真正创建后端 draft connection。

因此 `require_tls` 不能只在“最终提交”时生效，必须从测试连接开始就进入同一条真状态链。

## 3. 目标要求

### 3.1 真状态收口

`require_tls` 不进入单个网络盘记录，而是单独收在一个按 `server_addr` 索引的顶层字段中。

建议正式语义为：

```text
server_addr -> require_tls(bool)
```

例如：

```json
{
  "networkServerRequireTls": {
    "test.staticplant.top:9736": true
  }
}
```

固定规则：

- 同一个 `server_addr` 只有一个 TLS 决策。
- 网络盘记录不再保存第二份 `require_tls`。
- draft、import、restore、rescan、reconnect 都读取这一个来源。

### 3.2 默认值与复用规则

对一个此前从未出现过的 `server_addr`：

- draft 默认 `require_tls=true`
- import 默认 `require_tls=true`

对一个已经存在正式 TLS 决策的 `server_addr`：

- draft 输入的 TLS 开关失效，跟随已有决策
- import 带来的 TLS 值失效，跟随已有决策
- 连接复用、rescan 和 restore 也只能跟随已有决策

优先级固定为：

```text
existing server_addr policy
  > draft/import incoming value
  > default true
```

### 3.3 老配置缺失 TLS 决策时不能擅自决定

如果持久化磁盘列表里已经存在某个 `server_addr`，但顶层 `require_tls` 表里没有该地址：

- 不能擅自默认 `true`
- 不能擅自默认 `false`
- 必须视为“TLS 决策未决”

后续需要在启动链提供一个用户决策入口，让用户决定这些 server 是否强制启用 TLS。

本阶段只为这个能力留接口和状态，不实现最终对话框。

### 3.4 无引用地址自动删除

如果 `require_tls` 表里有某个 `server_addr`，但当前已经没有任何正式网络盘引用它：

- 该项在保存时直接删除

也就是：

- 磁盘列表是 server TLS 决策表的引用来源
- 顶层 TLS 决策表不能长期保留孤儿项

## 4. 工作内容

### 4.1 配置与持久化

- 在 `client.json` 顶层增加 `server_addr -> require_tls` 映射字段。
- 网络盘记录不新增 `require_tls` 字段。
- 保存配置时，根据当前正式网络盘列表对该映射做 prune。
- restore 时识别“网络盘存在但 TLS 决策缺失”的未决 server 列表。
- 本轮会修改 `~/.yumedisk/client.json` 的 schema；这是本任务明确范围，不再沿用此前“先不动 `~/.yumedisk`”的限制。

### 4.2 运行时与连接获取

- connection 获取要读取 `server_addr` 对应的 `require_tls` 决策。
- draft 创建、browser import prepare、runtime rescan、session reopen 都走同一套 server TLS 决策读取逻辑。
- 不允许同一个 `server_addr` 在运行时混用不同 TLS 策略。
- 对未决 server，运行时必须有明确的阻断行为，不能静默回退成默认值。

### 4.3 Draft UI

创建网络盘对话框调整为：

```text
服务器地址
| 输入框            |
强制 TLS         开关
              测试连接
```

要求：

- 新 server 默认开关为开。
- “测试连接”从服务器地址同行移到单独一行，右对齐。
- 如果当前 `server_addr` 已经有正式 TLS 决策：
  - 开关显示该值
  - 开关禁用
  - 测试连接与后续 draft 创建都按该值执行
- 如果当前输入重新切回一个新的、未出现过的 `server_addr`：
  - 恢复为可编辑
  - 默认值重新为 `true`

### 4.4 Browser Import

当前 browser import 不是直接从外层 `yumedisk://...` URI 持有业务字段，而是通过 `entry=` 指向的 URL 获取导入数据。

因此 import 的 TLS 扩展必须和当前事实对齐：

- `require_tls` 明确来自 `entry` URL 请求成功后的 JSON 响应
- 不从外层 `yumedisk://...` URL 参数中直接解析 `require_tls`
- `require_tls` 进入 import 数据模型
- 由 browser import 后端在解析 JSON 时统一解析
- 前端只消费后端给出的正式结果

同时，`tools/yumedisk_protocol_simulator.py` 当前返回 browser import JSON 的模拟器也要同步更新：

- 模拟器返回 JSON 增加 `require_tls`
- 模拟器交互入口与默认示例数据同步增加该字段
- 相关导入验证把模拟器返回的 `require_tls` 视为正式测试输入，而不是临时桩数据

固定规则仍然是：

- import 遇到已有 `server_addr` 决策时，导入值失效，跟随已有决策
- import 遇到新 `server_addr` 时，使用导入值；缺失时默认 `true`

### 4.5 启动链未决接口

本阶段不实现最终“启动链提示用户决定 TLS”的对话框，但需要把接口和状态留清楚：

- restore 后能收集未决 server 列表
- 启动链能感知是否存在未决 TLS 决策
- 后续可在单一入口弹出用户决策对话框

这里当前不做：

- 不做最终 UI
- 不做完整交互流
- 不为未决状态设计多套兼容 fallback

## 5. 明确不做

本阶段不做以下内容：

- 不修改 `network-core` 已完成的 TLS 主线行为
- 不修改 client-facing TLS 的系统 CA 策略
- 不引入每个网络盘一份 `require_tls`
- 不让同一 `server_addr` 支持双策略并存
- 不实现启动链最终 TLS 决策对话框
- 不扩展自定义客户端 CA、跳过校验或其他新 TLS 产品能力
- 不把 browser import preview 变成一套独立的网络 draft 真状态

## 6. 开发原则约束

本阶段以 [开发原则](../development/development-principles.md) 为正式约束，具体落实如下。

### 6.1 极简核心原则

- 当前只做 `tauri-client` 接入 `require_tls` 的最小闭环。
- 只收一个 `server_addr -> require_tls` 表，不做多层策略对象、环境级策略或可插拔 TLS 解析器。
- 启动链未决对话框当前只留接口，不在这轮提前展开完整产品设计。
- UI 直接复用现有 `Element Plus` 的 `el-switch`、`el-form-item` 和现有 dialog 样式，不重复造控件。

### 6.2 激进更新原则

- 既然 `network-core` 已有 `require_tls`，`tauri-client` 不能继续维持“所有路径都默认 true，但又有局部例外”的历史行为。
- 新的 TLS 决策读取逻辑应直接替换当前各条路径内散落的默认行为，不长期保留双轨。
- browser import、draft、restore、rescan 都要收敛到同一规则，而不是每条链路各自补判断。

### 6.3 单一真实来源原则

- `require_tls` 的唯一正式状态源是顶层 `server_addr -> require_tls` 映射。
- 网络盘记录不保存第二份。
- 前端表单只持有交互态，不持有长期真状态。
- 连接建立时读取该映射并生成连接级配置，但不能反向形成新的长期事实源。

### 6.4 边界闸口原则

- 新 server 的默认值、已有 server 的复用覆盖、未决 server 的阻断，都必须在统一入口决策。
- 不能在 draft、import、restore、rescan 内部各自重复猜测默认值。
- browser import 的 TLS 解析要在 import 边界完成，并且只解析 `entry` URL 返回 JSON 中的字段；前端不根据外层 URL 参数或零散字段自行推断。

### 6.5 结构重构与层次依赖原则

- 如果当前 `tauri-client` 网络盘创建、import 和 restore 路径里已经出现 TLS 决策散落，应主动收成更清晰的 server policy 组件或集中读取口。
- 不允许只是给现有 DTO 和组件平铺一个字段，然后在每条链路里复制判断。
- 若现有网络盘 runtime 结构已经不适合承接 host-level policy，应按职责重构，而不是继续包补丁。

### 6.6 删除优先原则

- 一旦顶层 `server_addr -> require_tls` 表建立，旧的隐式默认逻辑应优先删除。
- 对无网络盘引用的 server TLS 项，保存时直接 prune，不保留“以后可能用到”的孤儿数据。
- 不保留多余的 per-disk TLS 镜像字段。

### 6.7 测试覆盖原则

- 要覆盖新 server 默认 true。
- 要覆盖已有 server policy 覆盖 draft/import 值。
- 要覆盖未决 server 的 restore / startup 阻断窗口。
- 要覆盖 prune 无引用 server 项。
- 要覆盖 browser import 扩展后的解析与复用规则。
- 要覆盖 `tools/yumedisk_protocol_simulator.py` 返回 JSON 已包含 `require_tls`，并与导入链实际解析口径保持一致。

不能只测“新建一个全新地址然后成功连接”的 happy path。

### 6.8 文档跟随实现原则

- 本文档当前描述的是计划口径。
- 真正实现后，要同步更新 `docs/projects/tauri-client/network.md` 和相关项目文档。
- 届时不能继续让项目文档只写“import 只解析 display_name/server_addr/claim_code”，而要同步改成“`require_tls` 也从 entry URL 返回 JSON 中解析”。

## 7. 当前建议的实施顺序

### 阶段 A：文档与规则定型

- 固定 `require_tls` 的 host-level 真状态模型。
- 固定老配置缺失 TLS 决策时的未决口径。
- 固定 prune 规则和 draft/import 优先级。

### 阶段 B：持久化与 restore

- 改 `client.json` schema。
- 接入 `server_addr -> require_tls` 映射。
- restore 能识别未决 server。

### 阶段 C：运行时与连接读取

- draft、import、rescan、reconnect 共用 server TLS policy 读取口。
- 同一 `server_addr` 不允许双策略并存。

### 阶段 D：Draft UI 与 Browser Import

- 接入 draft UI 开关与布局调整。
- 扩展 import 数据模型和复用规则。

### 阶段 E：启动链未决接口

- 给启动链补未决 TLS 决策的状态出口。
- 本轮只留接口，不做最终对话框。

## 8. 完成标准

只有同时满足以下条件，本阶段才算完成：

- `tauri-client` 对 `require_tls` 的真状态按 `server_addr` 单独持久化。
- 网络盘记录里不再维护第二份 `require_tls`。
- draft、import、restore、rescan、reconnect 都读取同一份 server TLS 决策。
- 已有 `server_addr` 决策能覆盖 draft/import 值。
- 新 `server_addr` 默认 `require_tls=true`。
- 无引用 server 的 TLS 项会被自动删除。
- 老配置里缺失 TLS 决策的 server 不会被系统擅自补值。
- 启动链已具备承接“TLS 决策未决”提示的状态接口。

## 9. 后续工作

本阶段完成后，再讨论以下后续项：

- 启动链 TLS 未决对话框的最终交互
- import 协议正式字段收口
- 如果未来需要，再讨论是否允许用户集中管理 server TLS policy
