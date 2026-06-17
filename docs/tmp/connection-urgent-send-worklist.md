# 连接层控制帧优先发送实现待办

## 0. 文档定位

本文件是这一版“连接层控制帧优先发送”的实现待办，不再讨论是否要做，而是固定这一轮开发的目标、接口、边界、约束和工作拆解。

它承接两份已有上下文：

- `docs/tmp/connection-urgent-send-draft.md`
- `docs/development/development-principles.md`

本文件只放在 `docs/tmp/`，表示它属于当前待办，不是正式协议，也不是已经完成的实现事实。

## 1. 本轮结论先固定

这一轮先固定以下结论，不再反复讨论：

- transport 帧颗粒语义不能变
- 当前正在发送的 frame 不允许被打断
- 这次只解决“发送侧队列饥饿”
- 不试图用心跳去拯救极差网络
- 若链路差到单个 `64 KiB` frame 发送都可能拖到接近或超过心跳窗口，则直接视为不适合继续网盘服务
- `SessionCloseNotice` 视为终止型控制帧
- 如果发送方想 graceful drain，本地必须在发 `SessionCloseNotice` 之前自己完成等待

## 2. 本轮目标

本轮目标是：

- 在不改变 wire format 的前提下，为连接层补一条“控制帧优先发送”能力
- 让控制帧在“当前 frame 发送完成后”优先于普通业务帧发送
- 保持普通业务帧原有发送路径和调用语义不变
- 给 urgent 发送补边界闸口，防止任意包进入 `urgent queue`
- 明确 `SessionCloseNotice` 发出后的本地会话行为

更具体地说，本轮需要落成以下能力：

- 普通帧继续走现有普通发送路径
- 控制帧走独立的 urgent 发送路径
- writer loop 先取 urgent，再取 normal
- 控制请求和控制响应都能走 urgent
- 关闭型控制帧发出后，同 session 的后续普通读写不再继续入队

## 3. 非目标

这一轮明确不做以下事情：

- 不改 transport 头格式
- 不改 request/response/notice 的业务 body 语义
- 不做半帧抢占
- 不做任意业务包插队
- 不做 heartbeat 合并、覆盖发送或单槽位去重
- 不重写服务端 `read -> handle -> write` 串行 runtime
- 不顺手引入多级优先级调度器
- 不在这轮重写 `gateway->storer` 整条链路的全部控制面调度

## 4. 接口口径

### 4.1 普通发送接口

普通发送接口保持现有调用语义不变。

这里的要求不是“名字必须改成某个新名字”，而是：

- 现有普通发送路径继续按现在的方式调用
- 普通业务调用方不需要因为这次优先级改造而整体改写调用模型

因此本轮口径固定为：

- 普通路径继续走现有 `send`
- 语义上等价于“进入普通队列”

如果某个具体文件当前方法名不是字面量 `send`，也不要求为了这份待办去强制改名；重点是：

- 普通调用面保持原样
- 不因为引入 urgent 能力而把全部调用点都改成新接口

### 4.2 抢占发送接口

新增：

- `send_urgent_control(payload)`

它的语义固定为：

- 当前正在发送的 frame 不打断
- payload 进入 `urgent queue`
- 下一次 writer 选择发送对象时，优先发送这类控制帧

### 4.3 边界闸口要求

`send_urgent_control(payload)` 不是泛用插队接口，它必须自带闸口。

闸口要求固定为：

- 只有被判定为控制帧的 payload 才允许进入 `urgent queue`
- 非控制帧一律拒绝进入 urgent
- 拒绝逻辑必须收在单一边界，不允许各调用点各自“凭自觉”决定

推荐口径：

- 在 `send_urgent_control(payload)` 内部做 header 解析和 op code 分类
- 如果 payload 不是允许的控制帧，直接返回错误

也就是说：

- `urgent` 的合法性由发送边界统一裁决
- 调用方不能绕过这个裁决直接塞 urgent

这符合“边界闸口原则”，也能防止后续有人把普通 `ReadAt/WriteAt` 塞进 urgent。

## 5. 控制帧范围

本轮 urgent 允许承载的控制帧范围固定如下：

- `ConnHeartbeat` request
- `ConnHeartbeat` response
- `AuthStart` request
- `AuthStart` response
- `AuthFinish` request
- `AuthFinish` response
- `SessionOpen` request
- `SessionOpen` response
- `SessionDescribe` request
- `SessionDescribe` response
- `SessionCloseNotice`
- `LinkHeartbeat` request
- `LinkHeartbeat` response

本轮明确不进入 urgent 的帧：

- `ReadAt`
- `WriteAt`
- `SessionDataChangedNotice`

现阶段先不要继续扩大范围，尤其不要把“看起来比较重要”的普通业务帧也放进去。

## 6. 当前现状

### 6.1 客户端发送侧现状

当前客户端发送侧已经有：

- 单独 writer 线程
- 本地出站排队
- 普通业务和心跳共用同一条发送路径

这意味着当前最直接的问题不是“没有排队机制”，而是：

- 所有 frame 都排在同一个普通序列里
- 在高并发读写下，控制帧会被普通业务长期挤在后面

### 6.2 连接层问题现状

当前已确认的退化包括：

- 心跳请求可能因为普通队列积压而迟迟没有发送机会
- 接受侧就算及时读到控制请求，控制响应也可能因为发送侧繁忙而迟迟发不出去
- gateway-storer 侧的 `LinkHeartbeat` 也存在同类风险
- `SessionCloseNotice` 如果跟在大量普通读写后排队，会把“session 已失效”的事实传播拖得很晚
- 这会形成“本地已关闭、对端未感知、旧请求还在队列里拖尾”的不干净状态

### 6.3 `SessionCloseNotice` 的现状语义

当前协议对 `SessionCloseNotice` 的语义已经很明确：

- 它是唯一正式 close 语义
- 它一旦送达，目标 session 已经失效
- 协议层不承诺 graceful close

所以当前实现待办不应把它当作“排队等前面的业务收尾”的消息，而应当当作“尽快传播失效事实”的终止型控制帧。

## 7. 目标实现形态

### 7.1 发送队列模型

本轮目标实现形态固定为：

- `normal queue`
- `urgent queue`

writer loop 规则固定为：

1. 若 `urgent queue` 非空，先取 urgent
2. 否则取 normal

这里不做单队列整体搬移，也不做当前 frame 抢断。

### 7.2 普通路径保持不变

普通业务路径要求尽量少动：

- 普通发送继续走现有调用面
- 进入普通队列的规则保持不变
- 普通业务 FIFO 保持不变

目标是只新增 urgent 能力，不把普通路径一并改复杂。

### 7.3 urgent 路径最小化

urgent 路径只为控制帧服务。

当前最小要求是：

- 提供 `send_urgent_control(payload)`
- 它内部完成合法性判定
- 合法才进入 `urgent queue`
- 非法则直接失败

不要在这一轮做：

- 任意调用点可选择 `urgent=true/false`
- 多种优先级数字等级
- 配置驱动的任意 op code 白名单
- heartbeat 合并或覆盖写入
- “只保留最后一颗 heartbeat” 这类新语义

这些都会把最小闭环复杂化。

### 7.4 heartbeat 这一版保持原样逐帧处理

这一版对 heartbeat 的额外约束固定为：

- 不改变 heartbeat 自身的收发语义
- 不引入 heartbeat 合并
- 不引入 heartbeat 覆盖
- 不引入 heartbeat 单槽位优化

也就是说，这一版只改“排队优先级”，不改“heartbeat 本身如何累计或去重”。

如果短时间内产生多颗 heartbeat，那么当前阶段仍按原样逐颗处理；后续是否需要专门做 heartbeat 合并，等这版优先发送能力稳定后再单独评估。

## 8. `SessionCloseNotice` 的额外要求

### 8.1 发出前的责任边界

如果某侧希望在本地等待在途 I/O 完成后再关闭，那么：

- 等待责任在本地调用方
- 不在协议层靠 `SessionCloseNotice` 的排队顺序表达

也就是说：

- “先等再发 close”是调用方策略
- “一旦决定发 close，就尽快传播”是连接层策略

### 8.2 发出后的本地状态

某个 session 一旦决定发出 `SessionCloseNotice`，本轮建议固定本地行为：

- session 进入 `closing`
- 新的同 session `ReadAt/WriteAt` 不再允许进入普通队列
- 尚未发出的同 session 普通业务帧，优先考虑本地失败返回

建议区分三类业务帧：

- 已发到 wire 上的
- 已被对端接收并进入处理链路的
- 还停留在本地普通队列里的

当前建议：

- 前两类允许自然完成
- 第三类尽量本地取消/失败

如果首版实现难度过高，允许先退一步：

- 先禁止新读写继续入队
- 已在普通队列里的旧读写暂时允许自然送出

但这只能是阶段性退让，不应被写成长期口径。

## 9. 与开发原则的约束关系

### 9.1 极简核心原则

本轮只做一个最小闭环：

- 普通路径不动
- 新增一条 urgent 控制路径
- 先解决最真实的发送侧饥饿问题

不允许顺手扩成：

- 多级优先级系统
- 任意业务插队系统
- 通用调度平台

### 9.2 激进更新原则

如果现有发送侧结构阻碍 urgent 能力落地，应直接收敛到新结构，而不是长期保留：

- 旧逻辑一套
- 新 urgent 逻辑再包一层

这轮应收敛到：

- 一套 writer 调度规则
- 一套 urgent 合法性闸口

### 9.3 单一真实来源原则

“某个 payload 能不能进 urgent”只能有一个最终裁决点。

不能出现：

- 调用方自己维护一份控制帧白名单
- 发送层内部再维护另一份白名单
- 测试辅助代码又偷偷维护第三份白名单

本轮需要明确一个唯一真源：

- `send_urgent_control(payload)` 内部的分类闸口

### 9.4 边界闸口原则

urgent 的合法性必须在发送边界集中校验。

不允许：

- 某个上层靠注释约定“这里只能传 heartbeat”
- 某个下层再补一次 if
- 另一个调用点又绕过检查

这轮必须做到：

- 所有 urgent 入口都经过同一个闸口

### 9.5 删除优先原则

如果在实现过程中出现：

- 旧普通路径逻辑
- 新 urgent 路径逻辑
- 外加临时中转包装层

就要优先判断能不能删掉中间层，而不是把过渡结构变长期结构。

### 9.6 测试覆盖原则

这轮属于并发与时序行为修改，测试必须补。

不允许只补一个“能发出去”的 happy path。

必须覆盖：

- 排队顺序
- 关闭状态
- urgent 非法输入
- session closing 后的读写行为

### 9.7 文档跟随实现原则

实现完成后需要同步更新：

- `docs/tmp/connection-urgent-send-draft.md`
- 若最终成为稳定行为，再决定是否上收进 `docs/projects/...` 或 `docs/protocols/...`

避免临时草案和真实实现长期分叉。

## 10. 具体工作内容

### 10.1 发送层结构改造

目标文件优先看：

- `windows/network-core/src/transport_client.rs`

工作内容：

- 在当前发送侧引入 `urgent queue`
- 保留 `normal queue`
- writer loop 改成“先 urgent，后 normal”
- 保持当前 frame 发送过程不可抢断
- 明确连接关闭时，两类队列如何一起退出

### 10.2 普通发送接口保持原样

工作内容：

- 保持现有普通发送入口和调用语义
- 不要求批量修改普通调用点
- 确保普通业务仍按 FIFO 排队

### 10.3 新增 `send_urgent_control(payload)`

目标：

- 为控制帧提供独立发送入口

工作内容：

- 定义 `send_urgent_control(payload)`
- 在内部解析 header
- 判断 op code 是否属于允许进入 urgent 的控制帧
- 合法则入 urgent
- 非法则返回错误

错误口径要明确：

- 是“非法控制帧”
- 不是“队列已满但你再试一次”

### 10.4 连接层控制帧调用切换

目标文件优先看：

- `windows/network-core/src/gateway_connection.rs`
- `server/internal/gateway/storer/rpc_client.go`

工作内容：

- 把 `ConnHeartbeat` request 切到 `send_urgent_control(payload)`
- 如有连接层内部生成的控制响应路径，也切到 `send_urgent_control(payload)`
- 认证、会话建立这组控制请求统一改走 urgent
- `SessionCloseNotice` 改走 urgent
- gateway-storer 侧的 `LinkHeartbeat` request 改走 `send_urgent_control(payload)`
- gateway-storer 侧收到 `LinkHeartbeat` 后生成的 response 也改走 `send_urgent_control(payload)`

这里要避免出现：

- 一半控制帧走 urgent
- 另一半控制帧还偷偷走普通路径

### 10.5 `SessionCloseNotice` 后的本地会话约束

目标文件优先看：

- `windows/network-core/src/disk_session.rs`
- 以及 session / connection 相关状态管理处

工作内容：

- 明确 session 进入 `closing` 或等价状态后的本地行为
- 禁止新的同 session `ReadAt/WriteAt` 继续入队
- 评估是否在首版实现里补“同 session 未发出旧帧的本地失败返回”

这里要注意：

- 关闭语义不能只停留在“发送了一个 notice”
- 必须和本地 session 可用性收束起来

### 10.6 错误与状态整理

工作内容：

- 为 urgent 非法入队定义清晰错误
- 为 session closing 后拒绝读写定义清晰返回口径
- 确保这些错误不会和普通 transport 断链错误混淆

## 11. 测试要求

至少补以下测试：

- 普通业务帧顺序仍为 FIFO
- 当 normal 队列已有积压时，控制帧在当前 frame 后优先发出
- 当前 frame 正在发送时，urgent 不会破坏半帧语义
- `send_urgent_control(payload)` 允许合法控制帧进入 urgent
- `send_urgent_control(payload)` 拒绝普通 `ReadAt/WriteAt`
- `AuthStart/AuthFinish/SessionOpen/SessionDescribe/ConnHeartbeat/SessionCloseNotice/LinkHeartbeat` 均命中 urgent 闸口
- 连接关闭时，urgent 和 normal 都能正确停止
- `SessionCloseNotice` 发出后，新同 session `ReadAt/WriteAt` 被本地拒绝
- 如果首版实现支持清理未发出旧帧，则验证这些旧帧被本地失败返回

如果时间允许，再补一类更贴近真实退化的测试：

- normal 队列先堆积大量普通业务帧
- 再发 `ConnHeartbeat`、`LinkHeartbeat` 或 `SessionCloseNotice`
- 验证控制帧先于后续普通帧发出

## 12. 验收标准

这一轮完成后，至少要满足：

### 12.1 行为验收

- 普通路径调用方式未被整体改写
- 新增 `send_urgent_control(payload)`
- 控制帧可以稳定绕过普通排队饥饿
- `SessionCloseNotice` 不再被前面的大量普通读写长期拖住
- `LinkHeartbeat` 不再被 gateway-storer 普通业务排队长期拖住
- 同 session 在 close 后不会继续接收新的普通读写入队
- heartbeat 在这一版保持原样逐帧处理，不引入新的合并/覆盖语义

### 12.2 结构验收

- urgent 合法性只有一个边界闸口
- 不存在多个位置各自维护控制帧白名单
- 不存在临时包装层长期悬挂
- 不存在“普通/urgent/兼容旧路径”三轨并存

### 12.3 测试验收

- 新增测试覆盖顺序、关闭、非法输入和 session close 行为
- 现有相关测试不被无意打坏

## 13. 建议实施顺序

建议按这个顺序推进：

1. 先改 `transport_client` 的双队列和 writer 选择逻辑
2. 再补 `send_urgent_control(payload)` 和其内部闸口
3. 再切 `gateway_connection` 的控制帧调用点
4. 再切 `gateway-storer` 侧 `LinkHeartbeat` 的控制帧调用点
5. 再补 `SessionCloseNotice` 后的本地 session 约束
6. 最后补回归测试

不要反过来从高层调用点先改一堆开关，再回头补发送层能力。

## 14. 本轮暂不展开的后续项

这轮做完后，下一阶段才考虑：

- 是否给 `SessionCloseNotice` 补更彻底的“同 session 未发出旧帧清除”
- 是否处理服务端接收侧/处理侧对控制帧的 fast-path

这些都是真问题，但不属于本轮最小闭环。

## 15. 当前一句话收口

这一版实现待办的核心不是“做一个通用插队系统”，而是：

- 保持普通 `send` 路径不变
- 新增 `send_urgent_control(payload)`
- 用单一边界闸口把控制帧送进 urgent
- 让控制帧优先于普通业务帧发送
- 并把 `SessionCloseNotice` 后的本地会话收束行为一起补齐
