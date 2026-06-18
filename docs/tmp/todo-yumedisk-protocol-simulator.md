# todo: yumedisk 协议模拟器与落地方案

## 0. 目标

本文件只承接两类内容：

- 用本地测试材料验证 `tauri-client` 是否能通过 `yumedisk://` 正常完成网络盘导入
- 给后续正式实现提供拆分明确的落地步骤

这里不讨论正式 `panel` 服务的完整实现细节；当前阶段允许先用 Python 起一个最小 HTTP 接口，模拟一次性 `entry` 预览与消费。

## 1. 当前收口前提

浏览器导入入口已收成：

- 常驻系统协议 `yumedisk://`
- 协议注册由安装器负责
- 协议回收由卸载器负责
- `tauri-client` 只负责消费 URI

当前导入目标不是先打通完整 `panel` 闭环，而是先验证：

- 协议调用是否能稳定拉起或唤醒 `tauri-client`
- `tauri-client` 是否能接住 `entry`
- `tauri-client` 是否能继续走真实网络盘导入主链

## 2. 测试入口形态

协议入口建议固定为：

```text
yumedisk://import-network-disk?entry=http%3A%2F%2F127.0.0.1%3A39081%2Fapi%2Fbrowser-import%2Fentry%3Ftoken%3D...
```

约束：

- 不把 `claim_code` 放进 URI
- 不把 `server_addr` 放进 URI
- URI 只承接一个自包含的 `entry` 链接
- `entry` 内部自带 token
- 本地测试 `entry` 可以指向 `http://127.0.0.1:39081/...`

## 3. Python 模拟器职责

Python 模拟器不模拟完整浏览器，但要同时承担两部分职责：

- 模拟“浏览器点击导入链接”
- 提供一个最小 HTTP 接口，供 `tauri-client` 执行 `entry preview / consume`

建议职责：

- 生成测试 token
- 管理 token 到测试材料的本地映射
- 启动本地 HTTP 接口
- 调用系统协议打开 `yumedisk://import-network-disk?entry=http%3A%2F%2F127.0.0.1%3A39081%2Fapi%2Fbrowser-import%2Fentry%3Ftoken%3D...`
- 可选打印当前 token 对应的测试材料，便于调试

建议映射字段至少包含：

- `token`
- `entry_url`
- `consume_url`
- `server_addr`
- `claim_code`
- `display_name`
- `expire_at`

建议最小 HTTP 接口至少包含：

- `GET /api/browser-import/entry?token=...`
- `POST /api/browser-import/consume?token=...`
- 可选 `POST /api/browser-import/revoke?token=...`

其中：

- `entry preview` 返回 `server_addr + claim_code + display_name + consume_url`
- `consume` 负责把 token 标记为已消费，避免重复确认
- token TTL 先固定为 `30s`
- token 过期或已消费后，系统中不再保留其映射
- `entry preview` 与 `consume` 在这两种情况下统一返回 `404`

模拟器不负责：

- 正式用户登录态
- 正式数据库
- 正式审计链

## 4. tauri-client 第一阶段落地

第一阶段只解决“协议进入客户端”：

1. 冷启动时读取启动参数中的 `yumedisk://...`
2. 热启动时第二进程读取 URI，并转交给第一进程
3. 第一进程收到 URI 后唤醒主窗口
4. 第一进程把 `entry` 写入独立 browser import 状态

这一阶段先不要求确认对话框完全成型，但要求：

- URI 不丢
- 多次触发时不出现明显覆盖或错乱
- 无效 URI 会被拒绝并记录可诊断错误

## 5. tauri-client 第二阶段落地

第二阶段解决“token 到真实导入”：

1. 客户端从 URI 里拿到 `entry`
2. 客户端对 `entry` 发起预览 HTTP 请求
3. 拿到 `server_addr + claim_code + display_name + consume_url`
4. 复用现有网络盘底层能力执行：
   - `connect`
   - `auth`
   - `session open`
   - `SessionDescribe`
5. 做唯一性检查：
   - `(server_addr, remote_disk_id)`
   - `(server_addr, remote_backend_id)`
6. 进入待确认导入态
7. 用户确认后调用 `consume_url`，然后写入本地列表并触发网络盘重扫

## 6. 代码拆分建议

建议至少拆成下面几层：

- `src-tauri/src/browser_import/`
  - URI 解析
  - 热启动 handoff
  - `entry` 链接校验与规范化
  - token 消费入口
- `src-tauri/src/state/browser_import/`
  - pending import 状态
  - 错误状态
- `src-tauri/src/commands/browser_import.rs`
  - 查询待确认态
  - 确认导入
  - 取消导入
- `src/features/browserImport/`
  - 独立确认对话框

测试 HTTP 模拟器建议单独隔离，不要和正式 `panel/api` 逻辑混在一起，避免后续替换困难。

## 7. 测试方案

第一轮验证至少覆盖下面几类用例：

1. 冷启动导入
   - `tauri-client` 未运行
   - Python 打开协议
   - 客户端被拉起并进入待确认导入态

2. 热启动导入
   - `tauri-client` 已运行
   - Python 打开协议
   - 第二进程成功把 URI 转交给第一进程

3. 无效 token
   - 客户端收到 `entry`
   - `entry preview` 返回 `404`
   - 客户端给出可诊断错误

4. 无效 entry 地址
   - URI 中的 `entry` 非法或不可达
   - 客户端拒绝请求或给出可诊断错误

5. 唯一性冲突
   - 已存在同 `(server_addr, remote_disk_id)` 或同 `(server_addr, remote_backend_id)` 盘
   - 导入被拒绝

6. 正常确认
   - 用户确认后
   - `consume_url` 成功
   - 本地列表新增网络盘
   - 网络盘重扫被触发

7. 过期或重复确认
   - token 超过 `30s` 或已被消费
   - `entry preview` / `consume` 统一返回 `404`
   - 客户端提示用户重新发起导入

## 8. 后续替换路径

等正式 `panel` 接入后，替换点应该尽量只收敛在 `entry` 对应的 HTTP 服务层：

- 当前：`entry` -> Python HTTP 模拟器 `entry preview` -> `server_addr + claim_code + display_name + consume_url`
- 后续：`entry` -> 正式 `panel` entry 服务 -> `server_addr + claim_code + display_name + consume_url`

下面这些能力应尽量保持不变：

- URI 入口
- 冷热启动 handoff
- `entry` 链接校验
- 独立确认对话框
- 真实 `gateway auth + SessionDescribe`
- 唯一性检查
- 写入本地列表与重扫
