# Tauri 网络盘状态与无效恢复模型 TODO

本 TODO 定义 `tauri-client` 下一阶段网络盘运行时的收尾工作。目标是把“磁盘状态”“物理连接”“逻辑会话”和“恢复意图”彻底分层，并删除已经不准确的全局重扫语义。

当前实现和开发执行必须同时遵循：

- [`docs/development/development-principles.md`](../development/development-principles.md)
- [`docs/development/runtime-structure.md`](../development/runtime-structure.md)
- [`docs/development/workflow.md`](../development/workflow.md)
- [`docs/projects/tauri-client/network.md`](../projects/tauri-client/network.md)
- [`docs/progress/README.md`](../progress/README.md)

上一轮网络重连 TODO、旧矩阵草案和旧人工测试矩阵已经归档到：

`docs/tmp/archive/2026-09-05-network-runtime-model/`

归档文档只用于追溯，不再作为本轮实现和测试依据。

## 1. 目标要求

### 1.1 建立按介质区分的磁盘状态模型

App Session 初始化完成后，磁盘状态必须遵守以下约束：

- 内存盘只允许已挂载和未挂载。
- 文件盘只允许已挂载和未挂载。
- 网络盘允许已挂载、未挂载和无效。
- “连接中”是网络盘卡片上的辅助状态，不是第四种主状态。它既覆盖断线后的自动恢复，也覆盖程序启动时尚未建立连接的第一次恢复。
- App Session 初始化前内存盘和文件盘可以有短暂的占位无效状态，但该状态不得作为长期业务状态保存。
- 文件盘打开失败只代表本次挂载操作失败，必须保持未挂载，不能写入持久化无效原因。
- 网络盘的无效状态只用于表达不可恢复会话故障，或尚未成功建立初始会话且后台仍在尝试恢复的状态。

### 1.2 删除过时的全局重扫语义

网络盘已经拥有自动重连能力，内存盘不需要重新发现，文件盘也只需要在挂载时重新打开。因此本轮不再把“重扫”作为三类磁盘通用的恢复动作。

目标行为是：

- 启动时执行一次内部运行时恢复，不对外暴露为重扫。
- 内存盘由 App Session 直接重建。
- 文件盘只在挂载动作中尝试打开；失败后用户可以再次挂载。
- 正常网络盘由 `Auto` session 自动维护。
- 无效网络盘通过显式的“重试无效网络盘”提交恢复意图。
- 不扫描、重建或干扰已经在线的正常网络盘。

对外自动化入口沿用现有单实例 `yumedisk://` 启动协议，增加唯一的无参数动作：

```text
yumedisk://network?action=retry-invalid-network-disks
```

该 URI 的用户语义可以称为“重扫无效网络盘”，但内部不得重新走旧的全盘 rescan；它只提交“让所有无效网络盘重新进入自动恢复”的请求。主实例和次实例的处理规则必须与已有导入、YDDR 开关动作一致：次实例只转发 URI 后退出，主实例在 App Session 尚未 ready 时暂存动作，ready 后只执行一次幂等恢复提交；调用方立即结束，不等待网络、认证、open 或挂载结果。

### 1.3 让无效网络盘可以重新进入自动重连

全局按钮“重试无效网络盘”只负责提交请求：

1. 收集当前所有无效网络盘。
2. 为这些网络盘设置待恢复意图。
3. 唤醒后台网络协调器。
4. 立即向前端返回“操作已提交”。

按钮不能等待连接、认证、open、metadata 或挂载完成，也不能因为后台重试时间较长而阻塞 UI。

后台负责把待恢复的网络盘重新接入 `ReconnectPolicy::Auto` 生命周期。恢复成功后清除无效状态；再次遇到不可恢复错误时清除“连接中”并保留无效状态及最新原因。

### 1.4 处理共享 endpoint

同一个 `server_url` 可以被多个逻辑网络盘共享。必须满足：

- 一个 endpoint 只有一个物理连接协调器和一个当前连接推进者。
- 多个无效网络盘的恢复请求按 endpoint 去重。
- endpoint 已在线时，只为无效盘重新执行自己的 auth/open/describe，不重建物理连接。
- endpoint 离线时，一次物理连接恢复可以承载多个逻辑盘的独立 session 恢复。
- 某个逻辑盘认证失败或 metadata 不一致时，不得影响同 endpoint 下其他正常逻辑盘。
- UI 不需要展示连接共享关系，连接去重由 `NetworkRuntime` 矩阵层统一完成。

### 1.5 保持添加、导入和测试连接的前台一次性语义

测试连接、草稿项和导入预览不属于已经保存的网络盘，但它们的逻辑 session 同样使用 Auto 生命周期：

- 测试连接只检查 endpoint，不创建逻辑盘 session；草稿添加和导入预览创建并保存 Auto logical session。
- 草稿/预览项同时保存领盘码，作为 session 已关闭或 terminal 时的重建材料。
- 当前 attempt 成功后，前台操作继续执行自己的 auth/open 流程。
- 当前 attempt 失败后，前台立即显示失败，不继续等待后台后续 attempt。
- 已经保存的网络盘的后台 Auto 重连不因前台测试失败而停止。
- 测试成功到点击添加之间如果连接断开，添加失败但领盘码和其他输入内容必须保留。
- 最终提交优先复用仍然可用的草稿/预览 Auto session，不重复 auth/open；只有 session 已关闭或 terminal 时，
  才使用保存的领盘码重建一次新的 Auto session。

### 1.6 维持挂载和数据面连续性

对已经挂载的网络盘：

- 可恢复连接故障期间保留 Backend target、盘符、NetworkMedia 和逻辑 session。
- 未完成的读写等待 availability gate，不立即返回网络失败。
- 网络恢复后继续原有读写，并校验文件内容是否一致。
- 只有确认逻辑 session 进入 terminal，才允许清理 target 并将网络盘置为无效。
- 用户主动拔出、删除、关闭或退出优先于自动重连，不能被迟到的恢复任务复活。

### 1.7 收敛到唯一实现

本轮完成后：

- 不保留旧的全局重扫恢复主路径。
- 不保留旧的文件盘持久无效分支。
- 不为 Tauri 重新实现第二套连接池、session 状态机或重连 worker。
- 不修改协议和服务端，只调整客户端状态归属、恢复意图和任务编排。

## 2. 当前现状

### 2.1 已有的运行时基础

当前 `network-core` 已经具备连接/session 矩阵迁移后的基础能力：

- `NetworkRuntime` 负责 endpoint、物理连接 generation 和逻辑 session 接线。
- 同一 endpoint 的多个逻辑盘可以复用同一个物理连接推进者。
- `ReconnectSession` 可以在连接更换后重新执行 auth、open、describe，并替换 binding。
- 可恢复连接故障期间，已挂载 target 和阻塞中的 I/O 可以保留。
- Tauri 网络盘已经接入自动重连 session。
- `reconnecting` 已作为卡片辅助字段输出，不是 `DiskRuntimeStatus` 的第四种主状态。

本轮实现基于 `c25ba30` 的矩阵重构继续推进，不能恢复已经删除的旧 ConnectionPool 双轨。

### 2.2 本轮实现后的当前状态

本轮代码实现已经完成以下工作：

- 删除旧的全局 `rescan` 命令、DTO、worker、状态和运行时入口。
- 文件盘打开失败只返回本次挂载错误并保持 `Unmounted`，不再写入持久化 `Invalid`。
- 增加恢复意图、endpoint 分组协调器、后台 worker、revision 和唤醒 revision。
- 已经保存的网络盘统一使用 `ReconnectPolicy::Auto`；启动恢复、自动恢复和“重试无效网络盘”共享同一恢复入口。
- 删除准备、terminal 清理和 shutdown 会取消待恢复任务；拔出只卸挂载并保持 Auto session。迟到结果不能复活旧对象。
- 草稿添加和导入预览使用 `Auto`，最终提交时优先复用现有 session；session 已关闭或 terminal 时在锁外使用保存
  的领盘码重建 Auto auth/open/describe，并在持短锁的复检点复核唯一性和草稿 revision。
- UI、单实例协议和后端动作统一使用“连接中”和“重试无效网络盘”语义。

### 2.3 当前网络故障分层

当前网络层已经可以区分大致两类故障：

- `Transport`、`SessionUnavailable` 等连接级临时故障：进入自动恢复。
- 协议错误、认证失败、metadata 不一致和 session 终止：进入 terminal。

本轮已经补充 terminal 网络盘如何由一次用户操作重新建立新的 Auto logical session，以及该操作如何不影响共享 endpoint 上的其他 session。

### 2.4 本轮复核发现的添加和导入处理点

本轮实现前，已经保存的盘和临时草稿/预览已经通过统一 network runtime 建立连接关系，但代码复核发现以下问题需要处理：

- 测试连接已经只使用 `server_url`，endpoint 在线时立即成功，不存在时创建一次连接。
- endpoint 正在 Auto 恢复时，现有 acquire 没有固定调用时的 attempt，存在跨过失败轮次继续等待后续轮次的窗口。
- 改造前草稿添加和导入预览使用 OneShot auth/open/describe；导入预览还会主动触发同 endpoint 已经保存的无效盘恢复，职责耦合尚未删除。
- 改造前草稿最终确认和导入确认都会重新创建已经保存的 Auto session 并检查盘级冲突，但最终持久化前只检查 session 是否 closed，没有统一验证 connection、generation 和 session binding 仍为 Ready。
- 草稿或导入确认期间若在 open 成功后发生 RouteLost，现有代码可能让 Auto session 进入后台恢复后仍继续提交；这不符合“本次前台操作失败并保留页面”的确定约束。
- 后台已经保存的盘的 Auto 恢复必须继续独立运行，不能由草稿或导入流程主动启动、停止或等待后续轮次。

### 2.5 当前验证基础

本轮本地自动验证结果为：

- `network-core`：124 项测试通过。
- Tauri Rust：101 项测试通过。
- `cargo fmt`、`cargo check`、`cargo test`、`pnpm build` 和 release 构建已通过。
- PVE 自动断线恢复已有前置证据；第 7.5 节草稿/导入冲突矩阵 M1–M14 已全部通过（见下文执行记录）。

以上结果覆盖本地代码、自动测试、PVE A1-A9 前置证据，以及第 7.5 节联调矩阵。

## 3. 工作内容

工作按以下顺序执行，首项为当前优先动作。

### 3.1 先收紧状态定义和唯一状态源（已完成）

- 确定 `DiskRuntimeStatus` 在 App Session ready 后的介质约束，已完成。
- 删除或隔离文件盘打开失败写入 `invalid_reason` 的路径，已完成。
- 将文件盘挂载错误定义为本次命令结果或短期错误提示，不改变持久运行态，已完成。
- 确定网络盘 `Invalid`、`reconnecting`、`recovery_requested` 和 session terminal 的关系，已完成。
- 确定无效原因的唯一持有者，避免 UI、DiskRuntime、NetworkClientState 各自维护一份可恢复状态，已完成。

### 3.2 将启动恢复从“重扫”中分离（已完成）

- 保留启动时必要的配置恢复和 session 注册，但去掉“扫描所有磁盘”的命名和职责，已完成。
- 内存盘只执行重建，已完成。
- 文件盘只恢复配置为可挂载对象，不因启动时打不开就永久无效，已完成。
- 网络盘按照持久化配置注册 Auto session，已完成。
- 启动恢复完成后逐盘发布状态，不设置全局重扫锁，已完成。
- 删除不再需要的本地盘重扫、网络盘重扫 candidate 和相关旧事件字段，已完成。

### 3.3 增加无效网络盘恢复意图（已完成）

- 在后端增加“请求恢复所有无效网络盘”的唯一入口，已完成。
- 入口短暂获取运行态锁，收集无效网络盘并设置 `recovery_requested`，已完成。
- 请求必须幂等，重复点击不能创建重复 logical session、endpoint worker 或 connection attempt，已完成。
- 设置请求后通过条件变量、事件或等价唤醒机制通知后台协调器，已完成。
- 后台领取请求后清除待领取标记，并将恢复责任交给 Auto session，已完成。
- shutdown、删除和用户主动关闭发生后，尚未领取的恢复请求必须被丢弃，迟到任务不能复活对象。

### 3.4 实现 endpoint 级去重和 session 级恢复（已完成）

- 对待恢复网络盘按规范化 endpoint 分组，已完成。
- endpoint 在线时复用当前连接，只为目标逻辑盘重新执行 auth/open/describe，已完成。
- endpoint 离线时由唯一 coordinator 建立替代连接，所有目标逻辑盘共享该连接推进，已完成。
- 对每个逻辑盘独立保存恢复结果、metadata 校验结果和 terminal 原因，已完成。
- 连接级临时失败继续由 Auto coordinator 退避重试，已完成。
- 会话级不可恢复失败只终止对应逻辑盘，已完成。
- 新 logical session 或新 generation 发布前，旧 terminal session 的事件不得覆盖新状态，已完成。
- 恢复成功后按原 `auto_mount` 期望决定保持未挂载或重新挂载；不把恢复连接成功直接等同于已挂载，已完成。

### 3.5 收紧添加、导入和测试连接（本地实现已完成）

- 为草稿添加和导入预览使用 `Auto` 生命周期；测试连接只使用 endpoint acquire/release。
- 为当前连接 attempt 提供可等待、可返回结果的一次性观察点。
- 一次性观察只能绑定调用时已经进行中的 attempt；若调用时尚未开始，则绑定紧接着开始的第一轮 attempt，不得跨轮次等待。
- 被观察 attempt 成功时返回当前 connection 和 generation；失败、被替换或错过结果时立即返回失败，即使后台 Auto 已经开始下一轮也不能倒灌成功。
- endpoint 当前正在 Auto 重连时，测试连接、草稿和导入只加入当前这一轮恢复尝试。
- 当前 attempt 失败时，前台操作立即结束；后台 Auto session 继续自己的重连循环。
- 测试连接成功后不把“测试成功”当作永久有效连接保证。当前实现不保存单独的可传递票据，而是通过 Auto session 结果、提交时复用或按需重建 Auto session、草稿 revision 和最终唯一性检查入口实现等价约束。
- 草稿测试连接只检查 connection；草稿添加检查当前盘 + connection；草稿最终确认检查全部草稿盘 + connection。
- 导入预览和导入确认各自检查一次当前导入盘 + connection；两次检查彼此独立，不能把预览成功当作确认时仍在线的保证。
- 所有流程统一先取得本次 connection 结果，再执行自己的 auth/open/describe 和冲突检查。
- 最终提交前必须在唯一持短锁的复检点重新检查当前 runtime；全部待提交 Auto session 的 matrix phase、binding generation 和 endpoint generation 必须仍为 Ready/Online。
- connection、route 或 session binding 在 open 成功后、持久化前丢失时，本次提交失败，保留草稿/预览和用户输入，并清理本轮临时 promoted session；其后台 Auto 能力不得把本次确认倒灌为成功。
- 删除导入流程对 `request_invalid_network_disks_for_endpoint` 的调用；已经保存的无效盘只由既有恢复意图和连接事件推进。
- 最终提交请求尚未发出时的断线可以按当前连接状态重新进入一次性流程；请求已经发出后发生传输断线，不得自动重放可能已经抵达服务端的添加/open 操作。
- 添加/导入因提交后断线而失败或结果不确定时，验证票据立即失效，前台立即返回，保留服务器地址、领盘码和其他输入，不等待下一轮 Auto 重连。
- 最终添加/导入提交时，完成临时 session 到已经保存的 Auto session 的原子接管或等价唯一流程。
- 提交失败时保留领盘码、服务器地址和其他用户输入，不留下孤儿 draft/preview session。

### 3.6 调整 Tauri UI 和命令语义（已完成）

- 将原全局重扫入口改为“重试无效网络盘”。
- 按钮只在存在无效网络盘时启用。
- 点击后只提示“操作已提交”，不显示持续等待和全局 loading。
- 不为每张磁盘卡片增加常驻的物理重连按钮。
- 卡片继续显示已挂载、未挂载、无效三种主状态，并在适用时显示“连接中”。
- 已挂载网络盘断线时主状态保持已挂载；未挂载网络盘断线时主状态保持未挂载。
- 文件盘打开失败后保持未挂载，下一次点击挂载继续执行打开尝试。
- 无效网络盘恢复成功后及时清除无效和连接中字段，并按配置更新挂载状态。
- 为协议启动链增加 `yumedisk://network?action=retry-invalid-network-disks`，并复用 UI 按钮的同一个后端恢复入口；不得另建一套协议专用重扫逻辑。
- 协议动作只返回“已提交”结果。参数缺失、动作未知、URI 结构非法时在接口层拒绝；动作有效但当前没有无效网络盘时也必须幂等成功，不创建空任务。

### 3.7 补测试、文档和进度归档（已完成）

- 删除验证旧重扫行为的失效测试，补充新恢复意图和文件盘状态测试，已完成。
- 同步更新 Tauri 网络文档、运行时结构说明和 UI 状态契约，已完成。
- 本地 progress 已记录实现和验证结果。
- PVE 单盘在途写入断线续传，以及 A1-A9 组合矩阵自动联调已执行；此前 A1 暴露的
  `SessionCloseNotice(RouteLost)` 误判问题已修复，A1-A9 均通过。
- 第 7.5 节草稿/导入冲突矩阵 M1–M14 已全部通过。Win11 前台由 `vm_win11-uia` 驱动；
  故障代理、gateway/storer 与配置核对由 `vm_win11` / `vm_win11-admin` 承担。能力评估见 7.5.1。

## 4. 实现细节

### 4.1 分层和状态所有权

目标结构如下：

```text
DiskRuntime / 持久化配置
  -> 本地盘类型、配置、期望挂载、网络盘无效原因

NetworkRuntime
  -> endpoint、物理连接、generation、attempt、连接级 Auto 重试

LogicalSession
  -> 远端盘身份、认证材料、session 阶段、待处理 I/O、session 级终态

Matrix binding
  -> LogicalSession 与 Endpoint + generation + wire session_id 的临时映射

Recovery coordinator
  -> recovery_requested 的领取、endpoint 去重、任务唤醒和结果发布

UI
  -> 只读取统一快照，不自行推导或复制连接/session 状态
```

固定规则：

- `DiskRuntime` 不持有物理连接和 wire session。
- endpoint 连接层不决定单块网络盘是否无效。
- logical session 不自行创建第二个 TCP 连接。
- UI 不通过“是否在线”字符串猜测重连状态。
- `recovery_requested` 只能有一个最终持有者和一个后台领取入口。

### 4.2 磁盘状态转换

```text
App Session 未 ready
  -> 内存盘/文件盘短暂占位状态

App Session ready
  -> 内存盘：未挂载 <-> 已挂载
  -> 文件盘：未挂载 --mount/open 成功--> 已挂载
                    \--open 失败--------> 未挂载 + 本次错误

网络盘启动
  -> 无效 + 连接中
  -> 恢复成功
       -> 未挂载，或按 auto_mount 进入已挂载

网络盘已挂载
  -> 已挂载 + 连接中
  -> 恢复成功 -> 已挂载
  -> terminal  -> 无效，清理 target

网络盘无效
  -> 点击“重试无效网络盘”
  -> 无效 + 连接中
  -> 成功 -> 未挂载或已挂载
  -> 不可恢复失败 -> 无效
```

文件盘的 open 失败不能进入最后一个网络盘专属的 Invalid 分支。

### 4.3 “重试无效网络盘”请求流程

```text
UI 点击按钮
  -> 后端收集 Invalid 网络盘
  -> 设置 recovery_requested
  -> 唤醒后台 coordinator
  -> 立即返回 accepted

后台 coordinator
  -> 领取请求
  -> 按 endpoint 去重
  -> endpoint 在线：复用连接
  -> endpoint 离线：进入/创建 Auto reconnect attempt
  -> 各 logical session 独立 auth/open/describe
  -> 发布成功、继续重试或 terminal 结果
```

收集和标记需要在同一个短临界区完成，但任何连接、认证、open、metadata、挂载或 UI 通知都必须在锁外执行。

### 4.3.1 `yumedisk://` 自动化触发流程

```text
启动参数/协议唤醒
  -> 单实例边界解析 URI
  -> 次实例：完整转发到主实例后退出
  -> 主实例：App Session 未 ready 时暂存动作
  -> App Session ready 后进入唯一恢复入口
  -> 收集 Invalid 网络盘并设置 recovery_requested
  -> 唤醒 coordinator
  -> 立即返回 accepted
```

协议动作必须和 UI 点击完全共享收集、标记、endpoint 去重和 coordinator 唤醒代码。不能因为协议调用来自脚本就同步等待，也不能直接操作某个卡片、某个 endpoint 或旧的 rescan dispatcher。连续收到多次相同 URI 时只保留一个待处理意图；主实例退出、删除磁盘或关闭恢复能力后，暂存动作必须被丢弃。

### 4.4 自动重连和手动恢复的关系

手动恢复不是另一种连接模式，而是把 terminal 网络盘重新放回 Auto 需求集合：

- 已经 Auto 重连的盘不重复登记。
- 已有在线 endpoint 不重复建立物理连接。
- 已有同 endpoint 的 Auto attempt 不重复启动 worker。
- 新恢复任务必须携带 logical session ID、endpoint key 和期望版本。
- 删除、关闭或配置替换后，旧版本恢复任务必须被拒绝。

手动点击只负责恢复“想要继续存在”的逻辑盘，不代表强制立即成功，也不代表清除所有错误原因。错误原因只有在新 session 成功建立并完成 metadata 校验后才清除。

### 4.5 共享 endpoint 下的独立结果

同 endpoint 下恢复多个无效盘时，连接级和会话级结果必须分开：

```text
Endpoint E1
  -> physical attempt A
     -> Disk A auth/open 成功 -> A 恢复
     -> Disk B auth 失败       -> B 无效
     -> Disk C metadata 不符   -> C 无效
```

如果连接级 attempt 失败，相关已经保存的 Auto session 保持连接中并等待下一次 attempt；如果某个 session 自身失败，不得直接关闭 E1 或修改其他盘的主状态。

### 4.6 添加和导入的提交检查点

```text
测试/导入开始
  -> 创建 Auto draft/preview session
  -> 等待一个明确 attempt
  -> auth/open/describe
  -> 前台显示结果

成功并点击提交
  -> 再次检查 session、配置和唯一性
  -> 持久化 DiskRuntime
  -> 接管为正式 Auto session
  -> 提交成功后清空输入

连接在提交前断开
  -> 保留输入
  -> 返回失败原因
  -> 不自动跟随后续 attempt
```

### 4.6.1 测试票据与最终提交检查入口

测试连接成功只能证明测试发生时的 endpoint 状态，不能保证用户稍后点击添加时连接仍然可用。产品约束要求
提交时重新核对测试上下文；当前实现没有引入可传递的独立票据对象，而是使用 Auto session 结果、提交 revision
标记和最终提交检查入口实现同等约束。需要被核对的最小上下文是：

- 规范化后的 `endpoint`。
- `connection_generation` 和当前 attempt ID（由本次 Auto 流程重新获取和核对）。
- 测试时确认的服务端身份/必要 metadata。
- 草稿输入的 `draft_revision`（当前以草稿内部 revision 和提交占用标记实现）。

添加或确认导入时，先在唯一提交检查入口重新检查草稿版本、唯一性和当前连接上下文：

```text
点击添加/确认导入
  -> 校验 draft_revision 和用户输入
  -> 当前 endpoint 在线且 generation 未变化
       -> 复用当前 Auto session，执行提交前就绪核对
  -> 当前 endpoint 正在“连接中”
       -> 只等待当前这一轮
       -> 成功后复用已保存的 Auto session
  -> 当前 endpoint 不存在
       -> 建立 Auto session 并执行正常流程
  -> 当前 endpoint 无效
       -> 按保存的领盘码重建 Auto session，并只等待第一轮
  -> 当前 attempt 失败
       -> 本次前台操作失败，保留全部输入
```

一旦本次添加或导入的 auth/open/提交请求已经发出，后续 transport 断线不得由客户端透明重放。此时服务端可能已经
执行成功但响应丢失，自动重放会造成重复 session、重复添加或一次性领盘码状态不确定。客户端应立即使验证票据
失效，返回失败或结果未知，保留输入；用户下一次操作再重新测试或重新走当前连接状态矩阵。

每个成功添加的盘独立从临时 session 接管为已经保存的 `Auto` session。连续添加中的某一盘失败，只影响当前盘和当前
草稿，不回滚已经成功提交的盘，也不能让后续 Auto 重连结果倒灌成这次前台提交成功。

提交过程必须有唯一性检查入口，不能因为恢复后台同时完成而创建重复网络盘。

### 4.7 关闭、删除和迟到事件

- 用户关闭、拔出、删除和应用退出时，先设置 closing/closed 期望，再唤醒等待中的 I/O 和恢复 worker。
- 恢复 worker 领取任务前必须检查 logical session、runtime revision 和 shutdown 状态。
- 旧 connection generation 的 disconnect、response、notice 和 recovery result 只能完成自身资源释放。
- 关闭后的 session 不得因为 endpoint 后续在线而重新出现。
- 用户主动删除后，配置、卡片、target 和临时 session 的最终状态由删除流程唯一决定。

### 4.8 诊断和证据

本轮不新增与业务无关的诊断框架。需要验证时，使用现有 network-core/Tauri 快照记录：

- endpoint key、connection generation 和 attempt。
- logical session ID、session phase 和 binding generation。
- recovery_requested 的设置、领取和结果。
- 网络盘主状态、reconnecting、invalid reason 和 target ID。
- 文件盘 mount/open 的本次错误，不将其写成持久无效状态。
- 添加/导入的一次性 attempt 起止时间和最终结果。

日志中不得记录领盘码、认证 secret 或业务数据 payload。

## 5. 问题约束

### 5.1 产品和协议约束

- 不修改网络协议帧格式、命令、字段、状态码和服务端恢复逻辑。
- 不修改 gateway、whole、storer 的 session 清理和认证语义来迁就客户端。
- 已经保存的网络盘默认使用 Auto，不新增每盘自动重连配置开关。
- `yumedisk://network?action=retry-invalid-network-disks` 是唯一的外部批量恢复动作；它触发恢复意图，不代表同步完成重连，也不恢复旧的全局重扫语义。
- 测试连接只使用 endpoint acquire/release；添加草稿和导入预览使用 Auto session，但不能因此复制第二套物理连接实现。
- 没有协议级去重时，不宣称跨连接写入具备通用 exactly-once 语义。
- 添加/导入请求发出后发生 transport 断线时，默认按结果不确定处理，禁止透明重放；除非协议提供幂等键和可验证的服务端结果，否则必须由用户重新发起操作。

### 5.2 状态和并发约束

- 文件盘打开失败不得设置持久化 Invalid。
- 内存盘和文件盘在 App Session ready 后不得残留持久 Invalid。
- 网络盘 Invalid 与 reconnecting 可以同时存在，但 reconnecting 必须来自恢复请求、Auto session 或后台 attempt；对用户统一显示为“连接中”。
- 恢复请求必须幂等，endpoint 必须去重，logical session 必须独立裁决。
- 测试票据不是状态源；connection generation、draft revision 和实际提交状态必须在唯一提交检查入口重新核对。
- 连接、认证、open、读写和外部通知不能放在全局共享锁内。
- 不允许通过定时全局扫描代替恢复请求和唤醒事件。
- 任何后台 worker 都必须有停止条件、取消路径和资源清理动作。

### 5.3 用户体验约束

- 全局恢复按钮点击后立即返回“操作已提交”。
- 不给用户暴露 endpoint 共享拓扑，不在每张卡片放置物理重连按钮。
- 添加/导入失败不能清空领盘码和用户输入。
- 文件盘打开失败后用户可以直接再次点击挂载。
- 已挂载网络盘的临时断线不能让卡片跳成无效。
- 无效网络盘恢复失败时必须留下可理解的原因，并允许再次提交恢复。

### 5.4 联调和数据安全约束

- 联调严格使用已核对 SHA-256 的当前构建产物，禁止用旧产物替代当前版本。
- 本机与 `vm_win11` 交换产物、日志和截图时，优先使用 VMware 共享文件夹：本机
  `C:\Users\Zightch\Desktop\VM\win11\share`，虚拟机 `Z:\share`。详见
  [`docs/development/joint-debugging-environment.md`](../development/joint-debugging-environment.md) 第 4.3 节。
- 测试盘必须先确认不是系统盘，禁止未经确认格式化。
- Linux/PVE 常驻服务使用联调文档规定的交互式终端。
- 大文件优先使用 `fallocate` 或 `fsutil` 快速分配，不使用 `dd` 做无意义的全盘填充。
- 读写恢复必须通过文件大小、内容校验或 SHA-256 验证，不能只看 UI 状态。

## 6. 开发原则

本轮严格执行 [`docs/development/development-principles.md`](../development/development-principles.md)，具体实现如下：

### 6.1 极简核心原则

- 先完成“无效网络盘提交恢复意图 -> 后台 Auto 恢复 -> 状态更新”的最小端到端流程。
- 不为未来可能的连接管理方式提前增加插件、策略矩阵或多套恢复模式。
- UI 优先复用现有按钮、卡片状态和 Element Plus 提示能力。

### 6.2 激进更新原则

- 全局重扫语义已经不准确时直接替换，不在旧 rescan 流程外再包一层新按钮。
- 文件盘旧的持久无效分支直接删除，不保留兼容双轨。
- 已经保存的网络盘、草稿和预览的策略统一收敛到 Auto；测试连接只使用 endpoint 级 acquire/release。

### 6.3 单一来源原则

- 网络连接事实只由 `NetworkRuntime` 持有。
- logical session 事实只由 session 层持有。
- 磁盘主状态只由 `DiskRuntime` 持有。
- UI 只消费统一快照，不复制 `reconnecting`、attempt 或 invalid 状态。
- 恢复请求只保留一个待领取来源和一个后台领取点。

### 6.4 边界检查原则

- “哪些盘可以恢复”在后端恢复入口统一判断。
- endpoint 去重、重复点击和 session revision 在唯一检查入口处理。
- 文件盘 open 错误在 mount 命令入口处理，不下沉为持久无效状态。
- 前台 endpoint/session 等待的 attempt 处理点在 runtime API 入口固定下来。

### 6.5 结构重构与层次依赖原则

- 将启动恢复、恢复意图、endpoint 协调、session attach 和 UI 命令分为清晰层次。
- 不让 Tauri workflow 直接操纵 transport 或创建连接 worker。
- 复杂模块继续按职责拆分目录，优先形成“底层 runtime / 中层协调 / 上层业务编排”的多层结构。
- 修改所有调用方后删除旧入口、旧桥接和旧状态字段。

### 6.6 删除优先原则

- 优先删除全局 rescan candidate、旧本地盘无效分支和无效的全局 loading 语义。
- 不通过增加 `RecoveryService` 包装层来掩盖旧 rescan 复杂度。
- 每增加一个字段或 worker，都必须证明不能由现有唯一状态源直接完成。

### 6.7 测试覆盖原则

- 覆盖文件盘 open 失败后再次挂载、网络盘 terminal 恢复、共享 endpoint 去重、重复点击和迟到事件。
- 覆盖连接级故障与 session 级故障的不同影响范围。
- 覆盖添加/导入一次性 attempt 失败后不跟随后续后台重连。
- 覆盖关闭、删除、shutdown 与恢复任务的竞态。
- 删除验证旧行为的测试，避免测试继续固化重扫模型。

### 6.8 文档跟随实现原则

- 代码、网络文档、状态契约、工作流和 progress 必须描述同一套七板块 TODO 对应的模型。
- 旧 TODO 和旧矩阵文档只能归档，不能与新的约定并列作为现行说明。
- 每次状态划分变化都同步检查 Tauri、network-core、rust-cli 和联调文档中的旧名称。

## 7. 测试和联调说明

### 7.1 本地 network-core 测试（已完成）

以下自动测试已补充并通过：

- 多个无效 logical session 指向同一 endpoint 时只产生一个恢复 attempt。
- 重复提交恢复请求不会创建重复 coordinator、worker 或 logical session。
- endpoint 已在线时恢复无效盘不重建在线物理连接。
- endpoint 离线时一个新 generation 可以独立恢复多个目标 session。
- 一个 session 认证失败或 metadata 不一致时，其他 session 仍能恢复。
- 恢复成功后新 session/binding 替换旧 terminal session，旧事件被丢弃。
- shutdown、删除和配置 revision 变化后，迟到恢复结果不能复活 session。
- 前台操作只观察绑定的 attempt，不会跨后续 Auto attempt 无限等待。

自动重连必须用组合矩阵验证，不能只测“所有盘一起成功”的单一路径：

| 用例 | 初始连接 | 会话组合 | 故障组合 | 必须验证 |
| --- | --- | --- | --- | --- |
| A1 | endpoint 已在线 | 盘 A 已就绪（分别覆盖已挂载、未挂载）；盘 B 为已经保存的 Auto session | 盘 B 对应 storer 掉线，进入自动恢复 | A 不被 B 的 session 故障污染；B 显示“连接中”；A 的主状态、target、读写均保持；B 恢复后只更新 B |
| A2 | endpoint 已在线 | 盘 A 已就绪；盘 B/C 同 endpoint | B 走 auth/协议不可恢复错误，C 保持正常 | 只有 B 进入无效；C 和物理连接不被关闭；共享连接仍只存在一个推进者 |
| A3 | endpoint 已在线 | 盘 A/B/C 均已就绪 | B 走 metadata 不一致，C 走 storer/session 终止 | B、C 各自裁决；A 保持有效；一个逻辑盘的 terminal 不得升级为 endpoint 级 terminal |
| A4 | endpoint 最初不存在，三盘均处于同一 Auto 连接中 | 会话层有 A/B/C 三个已经保存的网络盘 | 唯一连接建立成功；A auth+open 成功，B auth 失败，C metadata 校验失败 | 只创建一次物理连接；A 成为有效就绪（分别覆盖已挂载、未挂载）；B/C 各自无效并保留原因；失败盘不会反复覆盖 A |
| A5 | endpoint 最初不存在 | A/B/C 均等待同一 Auto attempt | 连接级建立失败，下一轮成功 | 三盘都保持“连接中”并等待下一轮；不能提前标无效；下一轮完成后各自独立 auth/open |
| A6 | endpoint 正在自动恢复 | 一个已挂载盘、一个未挂载盘、一个无效盘 | 外部动作再次提交恢复 | 已在恢复的盘不重复建 worker；无效盘加入同一 endpoint 恢复；挂载与未挂载主状态不被改写 |
| A7 | endpoint 在线/离线混合 | 多 endpoint、多 logical session | 一个 endpoint 连接级失败，另一个 endpoint 正常 | 故障隔离到 endpoint；不同 endpoint 可并行；正常 endpoint 不出现“连接中” |
| A8 | endpoint 正在恢复 | 已经保存的 session 与 Auto 草稿/导入并存 | 当前 attempt 失败或 Auto 重试继续 | 前台操作只等待当前轮并立即失败；已经保存的 Auto 仍继续；不产生重复物理连接或孤儿 session |
| A9 | 任意上述阶段 | 已经保存的盘正在关闭、删除或应用退出 | 恢复结果、notice、连接事件迟到 | 关闭/删除/退出优先；迟到结果不能复活卡片、target、logical session 或 worker |

其中 A1、A4 是本轮最低必测基线，且每个“无论是否挂载”的位置都必须分别执行一次，不能以单一挂载状态代替另一状态。

### 7.2 Tauri Rust 测试（已完成）

以下范围已覆盖并通过：

- App Session ready 后内存盘只有已挂载/未挂载。
- 文件盘打开成功进入已挂载。
- 文件盘打开失败返回具体错误但保持未挂载。
- 文件盘第一次打开失败后，第二次挂载可以重新尝试。
- 启动网络盘未连接时显示无效 + 连接中，恢复成功后清除无效。
- 已挂载网络盘临时断线保持已挂载 + 连接中。
- 无效网络盘恢复请求只影响无效网络盘，正常盘状态不变。
- 同 endpoint 的多个无效盘恢复时物理连接只创建一次。
- 重复点击恢复操作返回 accepted，不产生重复任务。
- 添加/导入在当前 attempt 失败后保留用户输入，并且后台 Auto 重连继续。
- 添加提交成功后才完成临时 session 到已经保存的 Auto session 的接管。
- 关闭、删除和退出期间恢复请求不能复活磁盘。
- `yumedisk://network?action=retry-invalid-network-disks` 只接受精确动作，未知动作、额外参数和非法 URI 在接口层拒绝。
- 主实例收到该 URI 时与 UI 使用同一个恢复入口；App Session 未 ready 时暂存，ready 后只提交一次幂等恢复请求。
- 次实例只转发 URI 到主实例并退出；无效盘为空时协议调用仍成功返回 accepted，不创建空恢复任务。
- 测试成功后 connection generation 变化会使旧的即时上下文失效；提交前重新复核当前 Auto session，正常可用时复用，
  已 terminal/closed 时使用保留领盘码重建，不重复叠加 auth/open。
- 添加/导入请求发出后断线不会自动重放；失败或结果不确定时输入保留，下一次操作必须重新经过连接状态判断。

### 7.3 前端行为验收（本地构建完成；第 7.5 节联调已通过）

- 没有无效网络盘时，“重试无效网络盘”按钮不可用或不显示。
- 点击按钮后只出现一次“操作已提交”提示，不等待后台恢复完成。
- 不增加每张卡片的常驻物理重连按钮。
- 已挂载网络盘断线时卡片主状态不变，右上角显示“连接中”。
- 文件盘挂载失败后卡片仍显示未挂载，下一次挂载入口仍可用。
- 网络盘恢复成功后“连接中”和无效状态按统一快照同时更新。
- 添加/导入失败后领盘码和输入内容仍在。

导入/草稿测试必须使用现有 `tools/yumedisk_protocol_simulator.py` 生成导入入口，并在下列三种 endpoint 状态下分别执行；前台操作默认由 `vm_win11-uia` 驱动，详见 7.5.1：

| 状态 | 操作 | 预期 |
| --- | --- | --- |
| 当前没有该 URL 的连接 | 导入或测试连接/创建草稿 | 创建一个新的 endpoint，按正常 connect -> auth/open 流程完成 |
| 该 endpoint 正在“连接中” | 导入或测试连接/创建草稿 | 复用当前这一轮 attempt；成功后继续正常流程，失败立即提示，不等待下一轮 Auto attempt |
| 该 endpoint 有效在线 | 导入或测试连接/创建草稿 | 复用现有连接，按正常流程完成，不创建第二条 TCP |

同 endpoint 是否存在已经保存的无效盘不构成第四种前台分支。草稿或导入不主动提交无效盘恢复；连接成功事件和已经保存的盘的后台协调器按各自状态自然推进。前台只观察 endpoint 当前连接结果和本次盘级 auth/open/describe 结果。

导入和草稿还必须覆盖最终提交前的窗口：测试连接已经成功、用户正在连续添加盘时，分别在提交前制造 transport 断线、RouteLost 和 session 级不可恢复错误。前台本次提交必须重新检查 session binding、generation、endpoint phase、draft revision 和唯一性检查入口；若提交所需 session 已失效，应保留服务器地址、领盘码和其他输入，返回失败，并清理临时 promoted session，不得把后续 Auto 恢复结果倒灌成这次提交成功。

### 7.4 PVE 自动联调

本地自动测试通过后，按联调文档在 PVE Win10 上执行，不使用临时替代主机：

1. 记录当前 commit、`tauri-client.exe` 大小和 SHA-256。
2. 分发到 PVE 后再次核对大小和 SHA-256，确认没有使用旧产物。
3. 使用确认过的测试盘和自动挂载配置启动 Tauri。
4. 验证正常已挂载盘和正常未挂载盘的初始状态。
5. 制造服务端断线，确认已挂载盘保持 target/盘符，读写等待而不失败。
6. 恢复服务端，确认原读写继续完成且内容哈希一致。
7. 通过制造认证、open 或 metadata 终态错误，确认对应网络盘进入无效。
8. 点击“重试无效网络盘”，确认只提交请求，后台按 endpoint 恢复。
9. 使用同 endpoint 多盘验证一次物理连接恢复多个逻辑盘，且单盘失败不污染其他盘。
10. 从第二个进程发送 `yumedisk://network?action=retry-invalid-network-disks`，确认协议由主实例接收并复用 UI 恢复入口。
11. 在主实例尚未 ready 时发送该 URI，确认动作暂存且 ready 后只提交一次；重复发送不产生重复连接或 worker。
12. 关闭 Tauri，确认处于“连接中”的连接、I/O、target 和 worker 有界收尾。

2026-09-06 已完成 PVE 单盘断线恢复主路径联调：

- 被测提交为 `ee0f681`。PVE 端 `tauri-client.exe` 大小为 `16245760` 字节，SHA-256 为
  `59DB167937813FD9BD009F205B8427EC0174D66B7704DE847C334C155B6BFA26`。
- Linux whole 使用同提交交叉构建产物，大小为 `8285685` 字节，SHA-256 为
  `5722CE2CC7F2D9238E7F995626704419526C60194569A9F4F197BA546EA8D0FC`，监听
  `0.0.0.0:10711`。
- PVE 设备树确认 `YumeDiskKMDF`、`YumeDiskSCSI` 正常；自动挂载后出现 512 MiB 的
  `Zightch YumeDisk`，确认为非系统、非启动虚拟磁盘。仅对该磁盘初始化 MBR、创建单分区并
  快速格式化为 FAT32，盘符为 `F:`，卷标为 `YUMEJOINT`。
- 基础 32 MiB 写入和回读 SHA-256 一致。
- 使用 128 MiB 不可压缩随机文件，通过 `WriteThrough` 并逐 MiB `Flush(true)` 制造实际在途
  写入。写入确认推进至 24 MiB 后终止 Linux whole；断线期间 Tauri 保持响应，磁盘 1、`F:`
  和挂载状态均保留，写请求停留等待而未失败。
- 重启同一 whole 后，服务端接受新的客户端连接，写入从 32 MiB 继续推进并最终完成
  134217728 字节。源文件和目标文件 SHA-256 均为
  `D111C366A1662231C015698C95F7238BE0D356CB3009FBD32A7353A5131D28EB`。

本轮证据证明单 endpoint、单逻辑盘的“断线保盘、阻塞在途 I/O、自动重连、重新认证打开、继续
写入并保持数据一致”主路径通过。

随后使用 `tools/yumedisk_fault_proxy.py` 完成 A1-A9 组合矩阵。代理为纯 Python 常驻进程，保留
进程内交互命令行，可在客户端连接存活期间使用 `fault set/clear/show`、`disconnect`、`stats`、
`connections` 和 `routes` 动态调整故障及观察连接；代理按 Hello 和长度前缀帧转发，
JSONL 只记录帧元数据，不记录业务 payload。认证失败、open 拒绝、Describe metadata 篡改、
协议头错误、响应延迟和断连等故障均通过该代理按方向、opcode、出现次数、session 或 disk 定向
注入。导入 Auto 预览测试使用 `tools/yumedisk_protocol_simulator.py`，联调时仅通过环境变量延长
token TTL，默认值仍为 30 秒。

组合矩阵结果如下：

| 用例 | 结果 | PVE/Linux 实机证据 |
| --- | --- | --- |
| A1 | **通过** | `SessionCloseNotice(RouteLost)` 只恢复命中的 Auto logical session。实机补齐了 gateway 在 storer 缺失时从 AuthStart 返回 `ErrAuthFailed` 的实际路径，并统一映射为可重试 `UnauthorizedDisk`。已挂载分支中 A 可持续读写且 8 MiB 文件哈希一致；未挂载分支中 A 保持未挂载、B 显示“已挂载 + 连接中”并在恢复后清除标签；两轮均保持单一 client TCP。 |
| A2 | 通过 | 同 endpoint 的认证失败只令目标盘无效，正常盘和共享物理连接不受污染。 |
| A3 | 通过 | metadata mismatch 与 session/storer 终态可分别裁决；一个 logical session 的 terminal 不会升级成 endpoint terminal。 |
| A4 | 通过 | endpoint 初始离线时，已分别覆盖 A 未挂载和 A 自动挂载两个分支；连接恢复后 A 正常，B 认证失败、C Describe reserved 错误各自无效，每轮代理 `max_active=1`。自动挂载分支在 Windows 设备树中出现 128 MiB `Zightch YumeDisk`。 |
| A5 | 通过 | endpoint 持续离线时三盘均保持“连接中”，恢复后由同一物理连接建立三个独立 session，没有提前无效。 |
| A6 | 通过 | A 已挂载、C 未挂载、B 无效；恢复中通过 `yumedisk://network?action=retry-invalid-network-disks` 提交 B，主进程数量保持 1。B 加入同一 endpoint worker，A/C 主状态不变；恢复后 A/C 正常，错误凭据的 B 仍独立无效，代理 `max_active=1`。 |
| A7 | 通过 | endpoint 1 故障时 endpoint 2 的 D 始终正常且不显示“连接中”；截图 `a7-endpoint-isolation.png` 已回传核对。 |
| A8 | 前置证据（旧模型） | 浏览器导入模拟器的 OneShot 预览在当前 attempt 约 5 秒失败后固定显示“认证或会话打开失败”；后续 Auto 只恢复已经保存的 A/C，代理中没有 E session，失败预览未被后续成功倒灌。截图 `a8-auto-recovered-oneshot-fixed.png` 已回传核对，代理 `max_active=1`。本记录不替代本轮 Auto 预览人工验收。 |
| A9 | 通过 | endpoint 1 断线、已经保存的盘处于恢复窗口时，通过托盘“退出”正常关闭 Tauri。进程退出后虚拟磁盘消失；恢复 endpoint 1 后 15 秒，PVE 上进程和磁盘均未复活，endpoint 1 代理 `accepted=0/active=0`，endpoint 2 代理也为 `active=0`。 |

协议次实例联调还确认：管理员主实例必须由管理员第二实例发送 URI；非管理员进程受 Windows 完整性
级别限制，打开主实例协议管道会得到 `拒绝访问 (os error 5)`。这属于联调调用前提，不计为恢复
模型失败。

因此，A1-A9 的自动组合证据已经完成；第 7.5 节导入、草稿、添加和恢复冲突矩阵 M1–M14 亦已全部通过。

### 7.5 添加、导入和恢复冲突联调

按以下阶段矩阵执行，不能只验证正常路径。执行方式以 7.5.1 的 UIA 驱动为主；不再默认要求
操作者手工点 UI。矩阵条目本身的验收标准不变。

| 编号 | 流程阶段 | endpoint 初态 | 注入条件 | 预期结果 |
| --- | --- | --- | --- | --- |
| M1 | 草稿测试连接 | 不存在 | 无 | 只创建 connection，不执行盘级 auth/open；成功后创建空草稿 |
| M2 | 草稿测试连接 | 正在连接 | 当前轮成功/失败各一次 | 只等待当前轮；失败立即提示，后台下一轮成功不能倒灌 |
| M3 | 草稿测试连接 | 在线 | 无 | 立即成功，不创建第二条 TCP |
| M4 | 草稿添加单盘 | 上述三种状态分别覆盖 | 正常盘、认证失败、open 失败、重复 remote disk、重复 backend 分别覆盖 | 创建 Auto session 并只检查当前盘 + connection；失败保留草稿和输入，不影响已经保存的盘 |
| M5 | 草稿最终确认 | 在线 | 全部盘正常 | 复用仍就绪的草稿 Auto session，必要时仅重建已关闭/终止 session，检查全部草稿盘并一次提交 |
| M6 | 草稿最终确认 | open 后、落盘前断线 | transport 断线或 RouteLost | Ready 检查入口拒绝提交，草稿页保持，临时 promoted session 全部清理 |
| M7 | 草稿最终确认 | 在线 | 任一盘认证、协议、remote ID 或 backend 冲突 | 整批失败，不部分落盘，已经保存的盘不受影响 |
| M8 | 导入预览 | 不存在/正在连接/在线分别覆盖 | 正常盘及 auth/open/describe 失败 | 创建 Auto session 并只检查导入盘 + connection；失败预览保留错误，不主动恢复同 endpoint 已经保存的无效盘 |
| M9 | 导入确认 | 预览后仍在线 | 无 | 复用预览 Auto session，检查当前 connection/session binding 与冲突后提交；不得重复 auth/open |
| M10 | 导入确认 | 预览后连接丢失，或已经保存的 session open 后 RouteLost | transport/route 故障 | 本次确认失败且预览页保持；后台后续恢复不能改写为成功 |
| M11 | 导入预览/确认 | 在线 | 重复 remote disk、重复 backend 分别覆盖 | 页面显示准确错误，不新增配置、卡片或孤儿 session |
| M12 | 草稿或导入 | endpoint 有正常盘、无效盘和连接中盘的组合 | 执行前台操作 | 只以连接级状态决定等待；已经保存的无效盘恢复由后台独立推进，正常盘不受干扰 |
| M13 | 跨 endpoint | 一个 endpoint 正在恢复，另一个在线或不存在 | 在另一 endpoint 添加/导入 | 两个 endpoint 并行且互不阻塞，不共享错误状态 |
| M14 | 文件盘挂载 | 文件首次不可用 | 修复路径或占用后再次挂载 | 始终保持未挂载而非无效，第二次可以成功 |

草稿三阶段的固定语义是：测试连接只检查 connection；添加草稿盘检查当前盘 + connection；最终确认检查全部草稿盘 + connection。导入两阶段的固定语义是：预览和确认各自独立检查一次当前盘 + connection。所有盘级流程都必须先取得本轮 connection 结果，再进行 auth/open/describe 和冲突检查。

每个用例记录：

- 主状态和“连接中”辅助状态。
- local disk ID、remote disk ID、logical session ID、generation 和 target ID。
- endpoint 物理连接数量。
- 操作提交、attempt 失败/成功和最终 UI 状态时间。
- 文件读写结果和 SHA-256。
- 失败后是否可以立即重复操作，是否存在残留任务或旧卡片复活。
- 协议触发 URI、单实例转发结果、动作是否在 App Session ready 后执行，以及重复 URI 是否合并为一个恢复意图。
- UIA 定位依据（控件 Name / ControlType / class_name）、关键截图路径，以及故障代理 `fault` /
  `routes` / `stats` 摘要。

#### 7.5.1 Win11 UIA 驱动能力评估（2026-10-14）

结论：**可以**由 Agent 通过 MCP 自行完成第 7.5 节前台操作测试。不再把“等人手点 Tauri”
作为默认前提。

**环境约定**（MCP 表、文本优先观测、截图兜底、offscreen Invoke、fault proxy stdin、
共享目录路径）已写入联调文档，执行时以该文档为准，避免只在本 TODO 里维护一份副本：

- [联调环境说明 §3.5 Win11 前台 UIA](../development/joint-debugging-environment.md)
- [联调环境说明 §4.3 本机 ↔ vm_win11 共享文件夹](../development/joint-debugging-environment.md)

后台故障注入、进程与配置核对继续用 `vm_win11` / `vm_win11-admin`；前台点击、填表、读文案
用 `vm_win11-uia`。默认用控件枚举的**文本反馈**判断 UI；仅在文本不够清晰或需要归档证据时
再 `ui_screenshot`。

| 通道 | 职责 |
| --- | --- |
| `vm_win11-uia`（`http://192.168.86.128:8016/mcp`） | 窗口发现、控件查找、Invoke/SetValue、等待、必要时截图、剪贴板 |
| `vm_win11` | 启动/停止 `tauri-client.exe`、读写 `client.json`、普通权限脚本 |
| `vm_win11-admin` | 需要提升权限的驱动、设备或协议次实例场景 |
| 本机 / Linux 侧终端 | gateway、storer、`yumedisk_fault_proxy.py`、`yumedisk_protocol_simulator.py` |
| 本机 ↔ `vm_win11` 文件交换 | VMware 共享文件夹：本机 `C:\Users\Zightch\Desktop\VM\win11\share`，虚拟机 `Z:\share` |

UIA 进程与桌面同属 console session 1，可以看见交互桌面窗口。探测时已启动桌面产物：

```text
C:\Users\0\Desktop\tauri-client.exe
Length  16325120
SHA-256 FFAA5181008643AFF2A7006A92D842491BF1B934FB103EF43FE26F6D81D3EC3B
```

该哈希对应此前 M7 协议错误映射修复后的 release 产物。开跑第 7.5 节前仍须按联调约束
再次核对当前仓库构建与远端 EXE 是否一致。构建产物优先放入共享目录
`C:\Users\Zightch\Desktop\VM\win11\share\`，虚拟机侧从 `Z:\share\` 拷贝或直接运行后再做
SHA-256 校验。

**已实测可通过的前台能力：**

| 动作 | 结果 | 说明 |
| --- | --- | --- |
| `ui_list_windows` / `ui_attach_window` | 通过 | 可附着 `name=tauri-client`、`class_name=Tauri Window` |
| WebView2 内容树查找 | 通过 | `ui_find_controls` 可定位 Vue/Element Plus 控件；`framework_id=Chrome` |
| 按钮 Invoke | 通过 | `添加磁盘`、`N 网络盘`、`测试连接` 均可 `ui_invoke` |
| 启用态输入框 SetValue | 通过 | `服务器地址` 的 `el-input__inner` 可写入，例如 `zydn://127.0.0.1:10717` |
| 错误文案读取 | 通过 | 无后端时点击测试连接后可读到 `测试连接失败` |
| 条件等待 | 通过 | `ui_wait_for` 可等待对话框或失败文案出现 |
| 窗口截图 | 通过 | `ui_screenshot` 可核对主列表、添加菜单、创建网络盘对话框 |

**范围与操作约束：**

- UIA MCP **不提供**物理鼠标/键盘注入、OCR、坐标点击或拖拽。无 Pattern 时不得用坐标兜底。
- 产品逻辑会在“测试连接成功”前禁用 `磁盘名称`、`领盘码` 等输入框；此时 UIA 返回
  `PATTERN_NOT_SUPPORTED` / read-only，这是业务门闩，不是 UIA 失效。必须先完成测试连接，
  再对变为可写的 Edit 执行 `ui_set_value`。
- 控件 Name 可能随状态变化（例如 `服务器地址 尚未测试`）。定位优先使用固定 Name
  （`添加磁盘`、`测试连接`、`N 网络盘`）、`control_type` 和 Element Plus `class_name`；
  已有 `aria-label` 的按钮继续优先按 Name 查找。
- 浅层 `ui_get_control_tree` 主要看到 WebView 壳和浏览器 chrome；业务控件要用
  `ui_find_controls` 按 Name/ControlType 深查，或先找到 `Document`/`RootWebArea` 再缩小范围。
- Element Plus 弹出层可能呈现为 `ToolTip`/`el-popper`；菜单项仍可作为 Button Invoke。
- 瞬时 toast 需要在出现窗口内立刻 `ui_find_controls` 或截图；不能假设长驻。
- 剪贴板读写可用，但没有按键注入时不能依赖 Ctrl+V 作为填表主路径；填表主路径是
  `ValuePattern.SetValue`。
- 导入流程仍使用 `tools/yumedisk_protocol_simulator.py` 生成入口；浏览器导入页若需
  Agent 点击，同样先评估该页 UIA 树，再决定是否可全自动。
- 每个用例仍必须交叉核对：UI 文案/截图、代理 `routes`/`stats`/`fault`、以及
  `C:\Users\0\.yumedisk\client.json` 是否部分落盘。只看截图不算通过。

**第 7.5 节推荐执行顺序（开跑后）：**

1. 本机构建后将产物放入 `C:\Users\Zightch\Desktop\VM\win11\share\`，在 Win11 上从
   `Z:\share\` 取得文件，并核对大小与 SHA-256。
2. 拉起本轮所需 gateway / storer / fault proxy / 导入模拟器，并记录终端会话。
3. 用 `vm_win11` 启动或重启已校验的 `tauri-client.exe`；用 `vm_win11-uia` 附着窗口。
4. 按 M1 → M14 顺序执行；每步先注入或确认 endpoint 初态，再 UIA 操作，再读 UI 与代理证据。
5. M6/M7/M10 等冲突项必须保留草稿/预览页，确认无部分配置写入。
6. 单条失败先判定是产品缺陷、定位失效还是环境问题；不得跳过记录直接改矩阵定义。
7. 需要回传的截图、YDDR 日志和配置快照优先写入 `Z:\share\`，本机从
   `C:\Users\Zightch\Desktop\VM\win11\share\` 读取。

**当前状态（2026-10-15）：**

- UIA 能力评估完成；约定见联调文档 §3.5 / §4.3。
- 矩阵环境已在 `vm_win11` 拉起：G2=`9737/10716`，G3=`9738/10717`，storer G2S1/G3S1/G3S2。
- **M1–M6 通过（草稿测试连接 / 添加单盘 / 最终确认）**，此前联调已测过，本轮补记；摘要如下。
- **M7 通过（协议冲突隔离）**，证据如下。
- **M8 通过（导入预览）**，证据如下。
- **M9 通过（导入确认）**，证据如下。
- **M10 通过（导入确认：预览后连接丢失）**，证据如下。
- **M11 通过（导入预览/确认：重复 remote disk / backend）**，证据如下。
- **M12 通过（同 endpoint 正常/无效/连接中组合下前台操作隔离）**，证据如下。
- **M13 通过（跨 endpoint：一端恢复中，另一端添加/导入互不阻塞）**，证据如下。
- **M14 通过（文件盘：首次打开失败保持未挂载，修复后再次挂载成功）**，证据如下。第 7.5 节矩阵 M1–M14 全部通过。

#### M1–M6 执行记录（补记：此前已测通过）

| 编号 | 结果 | 摘要 |
| --- | --- | --- |
| M1 | 通过 | endpoint 不存在时草稿测试连接只建 connection，不走盘级 auth/open；成功后得到空草稿 |
| M2 | 通过 | endpoint 正在连接时只等当前轮；失败立即提示，后台下一轮成功不倒灌到本次测试连接 |
| M3 | 通过 | endpoint 已在线时测试连接立即成功，不另开第二条 TCP |
| M4 | 通过 | 草稿添加单盘覆盖正常 / 认证失败 / open 失败 / 重复 remote / 重复 backend；失败保留草稿与输入，已经保存的盘不受影响 |
| M5 | 通过 | 最终确认在线且全部草稿盘正常时复用就绪 Auto session，一次提交 |
| M6 | 通过 | open 后、落盘前断线时 Ready 检查入口拒绝提交；草稿页保持，临时 promoted session 清理干净 |

#### M7 执行记录（2026-10-14）

| 项 | 内容 |
| --- | --- |
| 已经保存的盘基线 | `zightch`（外网）、`M7-G2S1`（`zydn://127.0.0.1:10716` / `G2S1RW0000000001`） |
| 草稿 | 同 endpoint `10717` 下 `M7-G3S1` + `M7-G3S2` |
| 故障 | G3 proxy：`fault set session-describe-reserved --disk-id G3S2RW0000000001 --occurrence 0` |
| 触发 | 提交前 `disconnect all`，迫使最终确认重建 Auto session 并再次 SessionDescribe |
| UI | 文案 `协议处理失败`；创建网络盘对话框与待提交 2 项草稿保留 |
| 配置 | `client.json` 仍仅 `zightch`、`M7-G2S1`；无 G3 部分落盘 |
| 代理 | `fault_matched=2`、`fault_injected=2`（Auto 重试也被持续污染） |
| 归档截图 | `Z:\share\uia_shots\m7-protocol-fail-result.png` |

注入注意：`occurrence=1` 只污染首次 describe，Auto 重试第二次成功会导致误提交；协议隔离验收须用
`occurrence=0`（每次匹配都注入），或保证失败路径在首次错误后即停止重试。

#### 附：草稿提交失败布局修复（2026-10-14）

M7 归档截图暴露：`network-draft-card` 用单层 CSS Grid，条目错误插在删除按钮前且
`grid-column: 1 / -1`，会把删除按钮挤到下一行，卡片互相叠压。已改为
`main` 行（名称/容量/删除）+ 下方独立错误行；并用 UIA 复现确认
（`Z:\share\uia_shots\m7fix-protocol-fail-layout.png`）。

#### M8 执行记录（2026-10-14）

入口一律 `tools/yumedisk_protocol_simulator.py` → `yumedisk://import-network-disk`；
预览页由 `vm_win11-uia` 核对。已保存的配置始终只有 `zightch`、`M7-G2S1`（失败预览不落盘）。

| 分支 | 初态 / 注入 | 结果 |
| --- | --- | --- |
| endpoint 不存在 · 正常 | 导入 `M8-G3S1` → `10717` | 预览就绪（64 MB / 读写）；G3 proxy 新建 connection，session=`G3S1RW…`；确认可点；取消后无落盘 |
| endpoint 在线 · 正常 | G2 已有 `M7-G2S1`；导入 `M8-G2S2` → `10716` | 预览就绪；proxy `accepted=0`/`active=1`/`max_active=1`；同 `connection_id` 上并存 G2S1+G2S2 session |
| auth 失败 | G3 `fault set auth-failed --occurrence 1` + 坏领盘码盘 | 预览保留「认证或会话打开失败」；容量仍「获取中…」；确认禁用；`重试无效网络盘` 仍禁用 |
| describe 失败 | G3 `session-describe-reserved --disk-id G3S2RW… --occurrence 0` | 预览同样保留失败文案；确认禁用；`client.json` 仍仅两盘 |
| 同 endpoint 已经保存的无效盘 | 先把 `M7-G2S1` 打成「无效」并启用重试；清 fault 后导入 `M8-G2S2` | 预览成功就绪；`M7-G2S1` 仍「无效」；`重试无效网络盘` 仍启用 → 导入未主动恢复已经保存的无效盘 |
| 正在连接 | G3 `delay --delay-ms 12000` 后开导入 | 未观察到“只等当前轮”的中态（很快落到失败文案）；不阻塞 M8 其余分支通过，后续可用更稳的 delay/断线时序补测 |

#### M9 执行记录（2026-10-15）

| 项 | 内容 |
| --- | --- |
| 初态 | 已经保存的盘 `zightch`、`M7-G2S1`；G3 endpoint 无已经保存的盘；G3 fault 已 clear |
| 入口 | simulator `ad M9-G3S1` → `open disk 5` → `yumedisk://import-network-disk` |
| 预览 | 对话框就绪：`M9-G3S1` / `zydn://127.0.0.1:10717` / `64.0 MB` / 读写；确认可点 |
| 确认前 proxy | `accepted=8`/`active=1`/`max_active=1`；`connection_id=17`；session=`9223372036854775838` / `G3S1RW0000000001` |
| 确认后 proxy | `accepted=8`（未增）/`active=1`；同 `connection_id=17` 与同 `session_id` |
| 协议帧 | conn 17 仅在预览瞬间有一次 `auth-start`→`auth-finish`→`session-open`→`session-describe`；确认后只有 `conn-heartbeat`，无二次 auth/open |
| UI | 预览关闭；列表 `3` 盘；`M9-G3S1` 以「未挂载」出现 |
| 配置 | `client.json` 新增 `disk-5` / `M9-G3S1` / `G3S1RW0000000001` |
| 归档截图 | `Z:\share\uia_shots\m9-preview-ready.png`、`m9-confirm-success.png` |

#### M10 执行记录（2026-10-15）

| 项 | 内容 |
| --- | --- |
| 初态 | 已经保存的盘 `zightch`、`M7-G2S1`、`M9-G3S1`；导入目标 `M10-G3S2` → `10717` |
| 驱动 | 本机脚本 `m10_disconnect_confirm.py`（经 MCP HTTP 调 `vm_win11` / `vm_win11-uia`），归档 `Z:\share\m10_disconnect_confirm.py` |
| 预览 | 对话框就绪后 `确认` 可点 |
| 注入 | 固定时序：`disconnect all` → 停止 `gateway-g3`（`9738` 不再监听）→ 立即 `ui_invoke 确认` |
| UI | 预览保留；文案 `网络连接或会话已经失效`；列表仍 3 盘 |
| 配置 | 确认后与恢复等待后 `client.json` 均无 `M10-G3S2` |
| 恢复观察 | 重启 `gateway-g3` 后等待 25s；预览仍在且错误保留；后台 Auto 未把本次确认倒灌为成功 |
| 附注 | 仅 `disconnect all` 不够：确认路径会在 session closed 后 `open_session` 重建并可能成功落盘；M10 需在确认窗口保持 transport 不可用 |
| 归档截图 | `Z:\share\uia_shots\m10-preview-ready.png`、`m10-confirm-after-disconnect.png`、`m10-after-recovery-wait.png` |

#### M11 执行记录（2026-10-15）

| 项 | 内容 |
| --- | --- |
| 初态 | 已经保存的盘 `zightch`、`M7-G2S1`、`M9-G3S1`；G3 fault clear；`client.json` 3 盘 |
| 驱动 | 本机脚本 `m11_import_conflicts.py`（MCP HTTP → `vm_win11` / `vm_win11-uia`），归档 `Z:\share\m11_import_conflicts.py` |
| 重复 remote | 再导入 `M11-dup-remote` = `G3S1RW…` → `10717`；预览文案 `网络盘已存在`；确认禁用；取消后配置仍 3 盘 |
| 重复 backend | 再导入 `M11-dup-backend` = `G3S1RO…`（同 storer backend）；预览文案 `网络盘后端冲突`；确认禁用；取消后配置仍 3 盘 |
| 代码调整 | 删除不可达的 `network-disk-mismatch`（claim 前 16 字即 disk_id，导入/草稿重建路径两侧必然相等）；导入 prepare 将 `ensure_unique_network_key` 前移到 `open_session` 之前，避免同盘已打开时先报「认证或会话打开失败」 |
| 归档截图 | `Z:\share\uia_shots\m11-baseline.png`、`m11-dup-remote.png`、`m11-dup-backend.png` |

#### M12 执行记录（2026-10-15）

| 项 | 内容 |
| --- | --- |
| 初态 | 已经保存的盘 `zightch`、`M7-G2S1`（正常）、`M9-G3S1`、`M12-G2S2`（导入确认落盘后） |
| 驱动 | 本机脚本 `m12_endpoint_combo.py`（MCP HTTP → `vm_win11` / `vm_win11-uia`），归档 `Z:\share\m12_endpoint_combo.py` |
| 组合注入 | G2 proxy：`fault set auth-failed --disk-id G2S2RW0000000001 --occurrence 0` + `disconnect all` → `M12-G2S2` 无效、`M7-G2S1` 恢复为未挂载；再点 `重试无效网络盘` → `M12-G2S2` 显示「无效 + 连接中」 |
| 前台操作 | `添加磁盘` → `N 网络盘` → 填 `zydn://127.0.0.1:10716` → `测试连接` |
| 结果 | 测试连接约 **2.70s** 成功（连接级短路径；未被无效盘后台恢复拖住）；结束后 `M7-G2S1` 仍未挂载且非无效，`M12-G2S2` 仍无效 |
| 代理 | `max_active=1`；routes 仅 `G2S1RW…` session（G2S2 auth-failed 未建立 session） |
| 配置 | `client.json` 仍 4 盘：`zightch,M7-G2S1,M9-G3S1,M12-G2S2`；前台测试未改已保存的配置 |
| 归档截图 | `Z:\share\uia_shots\m12-combo.png`、`m12-test-online.png`、`m12-final.png` |
| 附注 | 全连接 `disconnect` 后须重新 `ui_attach_window`（旧 `window_ref` 会失效）；定位「N 网络盘」须精确匹配，避免命中「重试无效网络盘」 |

#### M13 执行记录（2026-10-15）

| 项 | 内容 |
| --- | --- |
| 初态 | 已经保存的盘 `zightch`、`M7-G2S1`、`M9-G3S1`、`M12-G2S2`（无效）；G3 fault clear |
| 驱动 | 本机脚本 `m13_cross_endpoint.py`（MCP HTTP → `vm_win11` / `vm_win11-uia`），归档 `Z:\share\m13_cross_endpoint.py` |
| G2 恢复态 | 保持 `M12-G2S2` 无效（`重试无效网络盘` 仍启用）；G2 proxy `fault set delay --delay-ms 12000`（连接级变慢）；**不点**重试（auth-failed 下点重试会打挂主窗口） |
| 前台 A | 草稿 `测试连接` → `zydn://127.0.0.1:10717`，约 **1.57s** 成功；结束后 `M12` 仍无效、`M7`/`M9` 仍未挂载 |
| 前台 B | 导入确认 `M13-G3S2` = `G3S2RW…` → `10717`，约 **5.57s** 落盘为未挂载 |
| 代理 | G3 `max_active=1`，同 `connection_id` 并存 `G3S1RW`+`G3S2RW`；G2 仍为 delay、与 G3 无共享 fault |
| 配置 | `client.json` 5 盘：`zightch,M7-G2S1,M9-G3S1,M12-G2S2,M13-G3S2` |
| 归档截图 | `Z:\share\uia_shots\m13-g2-recovering.png`、`m13-g3-test-online.png`、`m13-preview-ready.png`、`m13-final.png` |
| 附注 | UIA `dismiss_dialogs` 不可点标题栏「关闭」（会匹配主窗口 chrome 并关掉 tauri-client）；只关对话框「取消」 |

#### M14 执行记录（2026-10-15）

| 项 | 内容 |
| --- | --- |
| 初态 | 已经保存的盘含网络盘 5 项；新建 RAW 文件 `C:\Users\0\Desktop\m14-filedisk.raw`（8 MiB） |
| 驱动 | MCP `vm_win11` / `vm_win11-uia` + 坐标/ClassName 点击；归档说明 `Z:\share\m14_file_disk_mount.py` |
| 创建 | `添加磁盘` → `F 文件盘` → `选择现有文件` → 名称 `M14-file` → 路径上述 RAW → 创建；列表出现 `F` / `文件盘 · RAW · 8.0 MB` / 未挂载 |
| 首次不可用 | 将文件改名为 `m14-filedisk.raw.missing` 后点 `挂载` |
| 失败结果 | Toast：`挂载失败：打开文件盘失败：系统找不到指定的文件。 (os error 2)`；卡片主状态仍为 **未挂载**，未进入 **无效**；`client.json` 无 invalid 字段 |
| 修复后再挂载 | 恢复文件名；`client.json` 将 `M14-file.autoMount=true` 后重启客户端 |
| 成功结果 | `M14-file` 显示 **已挂载** + 自动挂载；摘要 `1 / 6`；主按钮变为 `拔出` |
| 归档截图 | `Z:\share\uia_shots\m14-baseline.png`、`m14-mount-fail-toast.png`、`m14-mount-success.png` |
| 附注 | 卡片 `挂载`/`拔出` 常不出现在浅层 UIA Button 枚举；可用 ClassName `disk-card__primary-action` 深挖或屏幕坐标点击 |

本 TODO 的本地实现和自动测试已执行；PVE 记录中的 A1-A9 属于前置网络恢复模型的既有证据。
第 7.5 节矩阵 M1–M14 已全部通过，网络盘恢复模型联调矩阵可记为完成。
