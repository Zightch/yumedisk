# Network TLS Bootstrap Todo

## 1. 目标要求

本轮目标是按 [docs/progress/README.md](../progress/README.md) 与 `docs/development/workflow.md` 的单步执行要求，完成 network TLS 与 bootstrap 重构的实施待办收束。

目标要求如下：

- `client <-> gateway/whole` 只通过 `server_url` 决定 TLS，并删除 `server_addr + require_tls` 体系。
- `import`、`draft`、`restore`、`rescan` 全部统一切到 `server_url`，连接复用规则与客户端现有连接获取流程保持一致。
- `gateway -> storer` 拨号端只通过 `tls_enabled` 决定是否进入 TLS。
- 两条链路都改为 `TLS before Hello`，Hello 请求和成功响应 body 固定为空。
- listener 和拨号端的 cert/key/CA 约束、加载失败、stdout 报错和非零退出行为必须收紧到唯一边界入口。
- 删除旧 capability、旧强制 TLS 开关、旧 undecided TLS 状态和相关兼容分支。
- 每完成一个可独立验收的子步骤，必须同步测试、归档、正式文档和提交，然后停止等待下一步确认。

## 2. 当前现状

- 设计草案已落在 [network-tls-bootstrap-draft.md](./network-tls-bootstrap-draft.md)。
- 客户端配置、draft、import、restore、rescan 和连接池已经统一使用严格解析并规范化的 `server_url`。
- 客户端独立 `require_tls`、undecided TLS、Hello capability 和 Hello 后切层实现均已删除；`zydn/zydns` 已分别固定为明文/TLS-before-Hello。
- `gateway -> storer` 拨号端已收束为 `tls_enabled` 唯一开关，关闭时不加载预配置 cert/key/CA。
- gateway、whole、storer listener 已按 cert/key 是否成对配置决定明文或 TLS，TLS listener 在 Hello 前握手；对应正式协议和项目文档已同步。
- 剩余工作集中在第 4 项测试矩阵补齐与第 5 项最终归档。

## 3. 工作内容

1. [已完成] 客户端 bootstrap 顺序与 Hello 收束。
   把 `zydns` 改为 `TCP -> TLS -> Hello`；把 Hello 请求和成功响应 body 收回空值；删除 `require_tls`、Hello TLS capability 和相关错误分支。
2. [已完成] gateway-storer 拨号端 TLS 收束。
   引入 `tls_enabled` 唯一开关；把 TLS 移到 Hello 之前；保持 cert/key 和 CA 为可预配置但仅在 `tls_enabled=true` 时实际加载；保留 cert/key 成对约束。
3. [已完成] listener 侧 TLS 启动与错误边界收束。
   统一 gateway/whole/storer listener 的 cert/key 成对规则、启动期加载错误、stdout 报错和非零退出行为；删除探测、协商和降级路径。
4. 测试收束。
   补齐 bootstrap 顺序、模式不匹配、Hello 空 body、`tls_enabled=false` 保留路径但不访问文件等测试；清理失效旧测试。
5. 文档、归档与提交收束。
   每个子步骤完成后，按工作流更新 `docs/progress/YYYY-MM-DD.md`、同步正式文档、检查 `.gitignore`、提交当前稳定结果，并停下等待确认。

## 4. 开发原则约束

- 以 [network-tls-bootstrap-draft.md](C:/Users/Zightch/Desktop/driver/docs/tmp/network-tls-bootstrap-draft.md) 作为当前设计参考，但正式事实以后续实现和正式文档为准。
- 遵守“单一真实来源”：客户端 TLS 只看 `server_url` scheme，storer 拨号端 TLS 只看 `tls_enabled`，listener TLS 只看本地 cert/key 是否成对配置。
- 遵守“激进更新”和“删除优先”：不保留 `server_addr + require_tls`、Hello TLS capability、undecided TLS 和 UI 强制 TLS 开关的长期兼容层。
- 遵守“边界闸口”：URL 非法输入、cert/key 组合错误、已启用 TLS 时的加载失败，都必须在唯一入口集中拒绝。
- 遵守“测试覆盖”：优先覆盖协议顺序、模式不匹配、连接复用分叉、启动错误和无降级行为。
- 遵守“文档跟随实现”：`docs/tmp/` 只保留未完成待办，已完成事实进入 `docs/progress/`，正式对外口径只保留当前实现。
