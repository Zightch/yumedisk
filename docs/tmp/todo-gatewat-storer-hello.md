# gateway-storer hello 改造草案

## 0. 背景

当前 `client <-> gateway` 和 `gateway <-> storer` 两条连接边的 bootstrap 分层并不一致。

现状是：

- `client <-> gateway` 已经收成明确主链：
  - `TCP -> Hello -> transport -> Auth -> Session -> data plane`
- `gateway <-> storer` 仍然把 `StorerRegister` 作为第一跳业务动作来承担“对端是不是正常 gateway / protocol 是否匹配 / 是否可以继续进入业务层”的职责

这会带来两个直接问题：

1. 连接级 bootstrap 和业务级 register 混在一起，职责不清。
2. 如果后续要给 `gateway <-> storer` 增加连接级 `TLS`，当前链路中没有一个稳定、明确、可复用的协商位置。

因此，这一轮需要把 `gateway <-> storer` 也收成与 `client <-> gateway` 一致的固定分层：

```text
TCP
  -> Hello/bootstrap
  -> transport
  -> StorerRegister
  -> SessionOpen / SessionDescribe / ReadAt / WriteAt / SessionCloseNotice
```

这里的 `Hello/bootstrap` 直接参考现有 `client-gateway` 设计，不另造一套新协议家族。

## 1. 当前现状

## 1.1 `client-gateway` 已经有明确 hello 层

当前正式协议文档已经固定：

- [docs/protocols/network/client-gateway.md](../protocols/network/client-gateway.md)

当前实现也已经固定：

- `gateway` 在接入 client 时，先做 `bootstrap.AcceptClient(conn)`
- hello 成功后，才进入 `transport.NewRuntime(...)`

对应代码落点：

- `server/internal/bootstrap/hello.go`
- `server/internal/gateway/client/connection/runtime.go`

也就是说，`client-gateway` 已经明确区分了：

- 连接级 bootstrap
- framed transport
- 上层业务协议

## 1.2 `gateway-storer` 仍然把 register 顶在最前面

当前 `storer` 主动连 `gateway` 的主路径是：

```text
Dial TCP
  -> Register(conn)
  -> transport runtime
  -> data plane
```

当前代码落点：

- `server/internal/storer/gateway/link/runtime.go`
- `server/internal/storer/gateway/link/register_client.go`

当前 `gateway` 接收 `storer` 的主路径是：

```text
Accept TCP
  -> 直接进入 read loop
  -> 第一笔非 response 请求必须是 StorerRegister
  -> register 成功后把连接标记为 registered
  -> 继续处理 data plane
```

当前代码落点：

- `server/internal/gateway/storer/link_runtime.go`
- `server/internal/gateway/storer/register_gate.go`

## 1.3 当前 register 已经借用了 transport frame，但 bootstrap 分层仍然不成立

这一点要特别写清。

当前 `StorerRegister` 的收发并不是“纯裸 TCP body”，代码已经复用了：

- `transport.WriteFrame(...)`
- `transport.ReadFrameInto(...)`

也就是说，当前 wire 上已经借用了 `transport` 的 frame 格式。

但从系统分层看，问题仍然存在：

- 还没有一个独立、明确的 hello/bootstrap 阶段
- `StorerRegister` 仍然是连接建立后的第一道识别闸口
- `transport` 还没有被正式收成“hello 之后的统一业务承载层”
- `register` 仍然在承担 bootstrap 语义

所以当前真实现状更准确地说是：

```text
TCP
  -> 没有独立 hello
  -> 先用 transport frame 发送/接收 StorerRegister
  -> register 成功后进入长期 data plane
```

这和我们要的目标链路仍然不是一回事。

## 1.4 当前 register 承担了过多职责

当前 `StorerRegister` 同时承担了：

- 对端是否像一个正常 gateway
- 请求/响应 opcode 是否匹配
- gateway token 是否正确
- route 是否可以注册
- disk 身份是否可接受

这会导致两个问题：

1. 连接级问题和业务级问题没有分层。
2. 后续要插入 `TLS` 时，没有稳定的连接级协商位置。

按正确分层，这几类职责应该拆开：

- hello 负责：
  - 连接级协议识别
  - 版本协商
  - 能力协商
  - 是否切换下一层能力，例如未来 `TLS`
- register 负责：
  - route 身份绑定
  - `gateway_token`
  - `disk_id`
  - `auth_verifier`

## 1.5 当前正式文档也还没把这条边收对

当前文档现状：

- [docs/protocols/network/gateway-storer.md](../protocols/network/gateway-storer.md)
  - 还只列了 `StorerRegister / SessionOpen / ...`
- [docs/protocols/network/transport.md](../protocols/network/transport.md)
  - 只写了 framed transport，尚未把 `Hello/bootstrap` 和 transport 的边界关系写完整
- [docs/projects/server/network.md](../projects/server/network.md)
  - 对 client 已写 `Hello -> transport`
  - 对 storer 仍然写“接收/发送 `StorerRegister`”

这说明协议口径和实现口径在 `gateway-storer` 这条边上都还没真正收口。

## 2. 本轮目标

本轮目标非常明确，只做一件事：

把 `gateway <-> storer` 收成和 `client <-> gateway` 同风格的连接级 bootstrap 分层。

固定目标如下：

1. `gateway <-> storer` 固定主链收成：
   - `TCP -> Hello/bootstrap -> transport -> StorerRegister -> Session...`
2. `Hello` 只负责连接级协商，不承载 route 注册语义。
3. `StorerRegister` 只负责业务级 route 身份绑定，不再承担“是不是正常 gateway”的第一道识别职责。
4. `Hello` 完成后，后续所有 `gateway-storer` 业务消息都运行在 `transport` 之上。
5. 后续若要增加连接级 `TLS`，位置固定插在 `Hello/bootstrap` 决策之后，而不是再去改 register 语义。
6. 旧的“没有 hello、直接把 register 顶在最前面”的路径直接删除，不保留双轨兼容。

## 3. 本轮明确不做的内容

本轮不做下面这些事：

1. 不实现完整 `TLS` 证书体系。
2. 不实现完整能力协商矩阵。
3. 不改 `StorerRegister` 的业务 body 语义。
4. 不把 `disk_id / gateway_token / auth_verifier` 下沉到 hello 阶段。
5. 不在 hello 阶段承载 route 注册、disk 选择、权限语义。
6. 不保留“旧裸路径也能继续连”的兼容分支。
7. 不新增一套 `gateway-storer` 专属 hello 协议格式。
8. 不顺手改 `SessionOpen / ReadAt / WriteAt` 之类 data plane 业务语义。

换句话说，这一轮只收：

- bootstrap 分层
- hello 接入
- transport 边界收口
- register 职责回归
- 文档和测试同步

## 4. 和开发原则的对应

## 4.1 极简核心原则

- 直接复用现有 `server/internal/bootstrap` hello 设计。
- 不为 `gateway-storer` 再造第二套 hello 协议。
- 先把 `TCP -> Hello -> transport -> Register` 这条最小闭环跑通，不提前堆 `TLS` 证书体系和复杂能力协商。

## 4.2 激进更新原则

- 当前“register 兼做 bootstrap”的旧路径已经阻碍后续演进。
- 这轮直接替换成新的唯一主链。
- 不保留“有 hello”和“无 hello”双轨并行。

## 4.3 单一真实来源原则

- 连接级是否成立，只由 hello/bootstrap 决定。
- route 身份是否成立，只由 `StorerRegister` 决定。
- 不再让一个消息同时扮演“连接识别”和“业务注册”两种事实来源。

## 4.4 边界闸口原则

- hello 作为连接边界唯一闸口，负责协议版本和连接级协商。
- register 作为业务入口唯一闸口，负责 token / disk / verifier。
- data plane 只处理已经通过 hello 和 register 的合法连接。

## 4.5 结构重构与层次依赖原则

- bootstrap、transport、register、session 要恢复清晰层次。
- 不能继续让 register 处在 bootstrap 和 data plane 之间的模糊中间态。
- 如果 `gateway/storer` 接入代码因此出现明显职责混杂，应顺手拆出稳定的 bootstrap 子步骤，而不是继续堆在一个 runtime 里。

## 4.6 删除优先原则

- 删除旧的“无 hello 直接 register”路径。
- 删除围绕旧路径建立的测试和文档口径。
- 不引入长期保留的过渡壳。

## 4.7 测试覆盖原则

- hello 成功、hello 超时、hello 非法、register 成功、register 失败都要有明确测试。
- 旧测试如果还在验证“无 hello 可直接 register”，应同步删除或改写。

## 4.8 文档跟随实现原则

- 协议文档和 server 项目文档必须同步改成新的唯一口径。
- 不再让文档继续描述旧的 register-first 分层。

## 5. 目标协议口径

目标主链固定为：

```text
TCP
  -> Hello/bootstrap
  -> transport
  -> StorerRegister
  -> SessionOpen
  -> SessionDescribe
  -> ReadAt / WriteAt
  <-> SessionCloseNotice
  <- SessionDataChangedNotice
```

进一步解释如下：

### 5.1 Hello/bootstrap 的职责

- 校验对端是否在说我们支持的 hello 协议
- 校验协议版本
- 预留 server capability / future layer switch 位置
- 为未来 `TLS` 切换预留稳定插槽

### 5.2 transport 的职责

- 在 hello 之后提供统一 framed transport
- 承载后续所有业务消息
- `StorerRegister` 是 transport 上的第一笔业务请求

### 5.3 StorerRegister 的职责

- 用 `gateway_token` 校验 storer 是否允许注册
- 绑定 `disk_id`
- 绑定 `auth_verifier`
- 在 gateway route registry 中建立 route connection 身份

### 5.4 Session / data plane 的职责

- 只在 register 成功后运行
- 不再承担 bootstrap 或身份绑定职责

## 6. 故障语义目标

本轮应把 `gateway-storer` bootstrap 故障语义也一起收清。

建议固定如下：

1. `TCP connect` 失败：
   - 仍然属于普通连不上，走现有重连逻辑
2. hello 超时 / 非法 hello / 版本不匹配 / 明显异常响应：
   - 视为 bootstrap fatal
   - `storer` 直接退出，不进入普通重连循环
3. hello 成功，但 register 响应超时 / 非法响应 / reject：
   - 保持当前 bootstrap fatal 口径
   - `storer` 直接退出，不进入普通重连循环

这样可以把“端口打开但疑似不是正常 gateway”的情况，在更早的 hello 阶段直接拦住。

这也和前面已经收下来的设计一致：

- 真正的网络不可达：可重试
- 对端已接入但不是我们要的协议：直接结束，不持续打扰对端

## 7. 实现设计

## 7.1 直接复用现有 `server/internal/bootstrap`

本轮不新造 wire 格式。

直接复用：

- `bootstrap.AcceptClient(...)`
- `bootstrap.ConnectClient(...)`

如果后续觉得命名里的 `Client` 对 `storer` 角色语义不够准确，可以在 `bootstrap` 包内收一层中性命名入口，例如：

- `Accept(...)`
- `Connect(...)`

但不能因此 fork 两套 hello 实现。

也就是说：

- 可以调整调用入口命名
- 不能复制第二份 hello 协议逻辑

## 7.2 storer 侧改造目标

当前 `storer` 出站路径在 `server/internal/storer/gateway/link/runtime.go`。

目标改造为：

```text
Dial TCP
  -> hello/bootstrap
  -> register over transport
  -> runtime/data plane
```

具体工作：

1. 连接建立后，先执行 hello/bootstrap。
2. hello 成功后，才进入 `register`。
3. `register` 明确视为 transport 上第一笔业务请求。
4. `register` 成功后，再进入长期 data plane runtime。
5. hello 失败时，按 bootstrap fatal 语义上抛。

补充说明：

- 当前 `RegisterClient.Register(conn)` 已经使用 `transport.WriteFrame/ReadFrameInto`
- 本轮重点不是把这段逻辑改成另一套 frame 格式
- 而是把它放回“hello 之后的 transport 业务阶段”这个正确分层里

## 7.3 gateway 侧改造目标

当前 `gateway` 接入 storer 的路径在 `server/internal/gateway/storer/link_runtime.go`。

目标改造为：

```text
Accept TCP
  -> hello/bootstrap
  -> 进入 transport 业务阶段
  -> 第一笔业务请求必须是 StorerRegister
  -> register 成功后才认为 route connection 建立完成
  -> 再进入长期 data plane
```

具体工作：

1. `Accept` 到 TCP 连接后，先做 hello/bootstrap。
2. 只有 hello 成功后，才允许进入后续 framed 业务读循环。
3. `StorerRegister` 保持为第一笔业务请求。
4. register 成功后，才把该连接视为真正的 route connection。
5. hello 失败时，直接关闭连接，不进入 register/data plane。

## 7.4 register 和 heartbeat 的边界

当前 `gateway` 侧 runtime 在 register 前就启动了 heartbeat 相关逻辑。

这轮建议顺手把 bootstrap 边界收清：

- hello 阶段不是 data plane
- register 阶段也还是 bootstrap 尾段
- heartbeat/watchdog 应只服务已经建立好的 route connection

因此目标口径建议收成：

1. hello 前：
   - 不启动 heartbeat
2. hello 后、register 前：
   - 仍不把连接视为正式 route connection
3. register 成功后：
   - 才开始完整 route connection 生命周期

如果实现上需要保留“register 成功前也已有一个轻量连接对象”，那也只能是内部临时状态，不能把它和正式 route connection 混成一层。

## 7.5 future TLS 插槽

本轮虽然不实现 `TLS`，但 hello 之后的层切换位置要固定下来。

目标口径是：

```text
TCP
  -> Hello/bootstrap
  -> (future optional TLS layer switch)
  -> transport
  -> business messages
```

也就是说：

- hello 是连接级协商层
- transport 是业务承载层
- `TLS` 若加入，应该放在 hello 决策之后、transport 之前

不能做成：

- 在 `StorerRegister` 里协商 TLS
- 或在 data plane 运行到一半再切换底层

## 8. 代码改造范围

预计涉及下面这些位置。

### 8.1 server 代码

- `server/internal/bootstrap/hello.go`
  - 直接复用，必要时只做中性命名整理
- `server/internal/storer/gateway/link/runtime.go`
  - 在 register 前接 hello/bootstrap
- `server/internal/storer/gateway/link/register_client.go`
  - register 保持业务请求角色，必要时调整注释和错误分类
- `server/internal/storer/role_runtime.go`
  - 继续承接 bootstrap fatal 冒泡
- `server/internal/gateway/storer/link_runtime.go`
  - 在进入业务帧循环前先接 hello/bootstrap
- `server/internal/gateway/storer/register_gate.go`
  - 保持 register 作为业务级唯一闸口

### 8.2 测试

- `server/internal/bootstrap/*`
- `server/internal/gateway/storer/*_test.go`
- `server/internal/storer/gateway/link/*_test.go`
- `server/internal/storer/integration_test.go`
- 视情况补 `gateway` 集成测试

### 8.3 正式文档

- `docs/protocols/network/transport.md`
- `docs/protocols/network/client-gateway.md`
- `docs/protocols/network/gateway-storer.md`
- `docs/projects/server/network.md`

## 9. 测试要求

本轮至少需要覆盖下面这些窗口。

## 9.1 hello 成功主路径

- `storer` 成功 dial
- hello 成功
- register 成功
- 后续 `SessionOpen / ReadAt / WriteAt` 正常

## 9.2 hello 非法或不匹配

- 直接发错误 magic
- 发错误 hello version
- 发错误 hello message type
- hello body 非法

期望：

- gateway 侧拒绝
- storer 侧把它归类为 bootstrap fatal

## 9.3 hello 超时

- TCP 已建立
- 对端不返回 hello 响应

期望：

- 在 hello 超时窗口内失败
- storer 直接退出，不进入普通重连循环

## 9.4 register 仍然是 transport 上第一笔业务请求

- hello 成功后，不发 register，直接发其他业务消息

期望：

- gateway 拒绝
- 连接不进入已注册状态

## 9.5 旧无 hello 路径必须失效

- storer 端不先走 hello，直接发旧 register

期望：

- 不兼容
- 明确失败

这条很重要，因为它验证我们是否真的按开发原则第 2 条收成唯一新路径。

## 9.6 register 失败窗口

- token 错
- disk 冲突
- opcode 错
- register response 超时

期望：

- 维持当前 bootstrap fatal 口径
- 不进入重连循环

## 10. 文档更新要求

正式文档需要同步收成下面这套唯一口径。

### 10.1 `transport.md`

要补清：

- hello/bootstrap 是连接级边界
- transport 是 hello 之后的 framed 业务层
- transport 不负责定义 hello 本身

### 10.2 `gateway-storer.md`

要补清：

- 固定主链：`TCP -> Hello -> transport -> StorerRegister -> Session...`
- `StorerRegister` 是 transport 上第一笔业务请求
- hello 和 register 职责分层

### 10.3 `client-gateway.md`

这一份不一定有大改，但至少要和共享 bootstrap 口径对齐，避免两条边看起来像两套无关设计。

### 10.4 `server/network.md`

要把 `gateway` 与 `storer` 的当前实现口径同步改成：

- `gateway` 对 client：`Hello -> transport -> ...`
- `gateway` 对 storer：`Hello -> transport -> StorerRegister -> ...`
- `storer` 对 gateway：`Dial -> Hello -> transport -> StorerRegister -> ...`

## 11. 本轮完成后的最终状态

本轮完成后，我们要得到的不是“又多了一层补丁”，而是新的唯一主链：

```text
client -> gateway:
TCP -> Hello -> transport -> auth -> session -> data plane

storer -> gateway:
TCP -> Hello -> transport -> StorerRegister -> session -> data plane
```

这样可以一次性解决三件事：

1. 两条连接边的 bootstrap 分层统一。
2. `register` 的职责回归到业务身份绑定。
3. 后续 `gateway <-> storer` 增加连接级 `TLS` 时，有明确、稳定、单一的位置可插入。
