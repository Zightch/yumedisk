# Tauri 网络盘自动重连 TODO

本文档记录当前自动重连阶段的目标、实现基线和真实联调结果。自动重连核心代码和本轮 PVE/Linux 联调已经完成；剩余的缓存旁路、未缓存 I/O 挂起证据和关闭耗时口径作为后续增强边界保留，不将缓存本地完成误判为网络恢复证据。

## 1. 目标要求

### 1.1 真实环境验证自动重连

- 在 PVE Win10 上运行当前提交构建的 `tauri-client`。
- 使用自动挂载配置创建至少一个网络盘，并确认盘符已经由当前 Backend target 挂载。
- 在服务端运行期间停止 Linux `gateway/whole` 服务，确认客户端进入可恢复断线状态。
- 重新启动同一个服务端，确认客户端自动完成新物理连接、认证、开盘和描述，不需要 UI 重扫或重新添加网络盘。

### 1.2 验证磁盘逻辑存在和 UI 分层

- 已挂载网络盘在可恢复断线期间主状态仍为“已挂载”，原 target 不被删除。
- 卡片右上角出现“重连中” badge，且它位于“自动挂载”和“缓存中”之前。
- 恢复完成后“重连中”消失，主状态和盘符保持稳定。
- 若测试未挂载但仍保留 live session 的网络盘，主状态保持“未挂载”，不能被误判为“无效”。
- 只有认证、协议、元数据等不可恢复故障才进入“无效”；主动拔出、删除和退出不允许被重连流程复活。

### 1.3 验证业务 I/O 可以跨断线恢复

- 断线前已经提交但尚未完成的 read/write 不立即变成普通网络失败，而是在 `DiskSession` 的 availability gate 等待。
- 断线期间到达的新 read/write 也通过同一 availability gate，不得绕过逻辑 session 使用旧物理连接。
- 服务恢复后，挂起的读写和恢复后的新读写能够继续完成。
- 读写恢复后的文件内容必须用 SHA-256 或固定内容校验，不能只看命令退出码。
- cache flush、后台回写和直通 I/O 都需要覆盖至少一条断线恢复场景。

### 1.4 验证服务端重启后的身份处理

- 服务端重启后客户端必须再次执行 `auth -> open -> describe`。
- `backend_id` 发生变化时，只要 `remote_disk_id`、容量和只读属性符合预期，客户端不得进入无效。
- `remote_disk_id`、容量或只读属性不一致时，客户端必须进入无效，并清除“重连中”。

### 1.5 验证生命周期收束

- 重连期间关闭 Tauri，所有等待的 I/O 被唤醒，进程能够退出，不发生无限等待。
- 重连期间拔出或删除磁盘，session、target 和缓存资源被清理，服务端恢复后不会重新创建已取消的 session。
- 同一 `server_url` 配置多个网络盘时，只使用一个共享 `GatewayRuntime` 和一个重连推进者，各逻辑盘的状态仍然独立。

## 2. 当前现状

### 2.1 代码基线

- Tauri 正式网络盘的唯一开盘入口已经使用 `DiskSession::new_with_auto_reconnect_in_runtime()`。
- `ConnectionPool` 以规范化 `server_url` 复用 `GatewayRuntime` 和物理连接资源。
- 一个 runtime 负责一个服务端的物理连接 generation、重连 worker 和多个逻辑 session。
- `ReconnectSession` 保存逻辑盘恢复所需的认证材料、期望 metadata、当前 binding 和阻塞 I/O 数量。
- 恢复流程已经固定为新连接上的 `auth -> open -> describe -> metadata 校验 -> binding 替换 -> 唤醒等待者`。

### 2.2 Tauri 状态基线

- `DiskRuntimeStatus` 仍只有 `Unmounted`、`Mounted`、`Invalid` 三种主状态。
- `reconnecting` 是后端快照和前端卡片右上角 badge，不是第四种主状态，也不写入持久化配置。
- 可恢复断线时，`NetworkMedia`、Backend target 和逻辑 `DiskSession` 保留；只有确认 terminal 才走失效清理。
- `ConnectionLost` 事件只清理非自动重连或已终态 session；终态错误由对应的逻辑盘事件收束。
- 用户主动关闭 session、拔出、删除和应用退出使用 closing/cancel 路径，优先级高于 reconnecting。

### 2.3 已完成的自动化验证

- `network-core` 当前全量测试通过，共 99 项。
- `tauri-client/src-tauri` 当前全量测试通过，共 101 项。
- 已覆盖共享 runtime、重连期间读写等待、临时 open reject、metadata mismatch、终态事件隔离、UI reconnecting 快照和关闭唤醒等单元场景。
- 已补充 connection waiter 在替代连接发布后被条件变量及时唤醒的回归测试。

### 2.4 本轮已完成的真实证据

- 当前提交 `8f8db37` 的 `tauri-client.exe` 已构建并分发到 PVE，产物大小为 `16137728` 字节，SHA-256 为 `FCDE54EC3A2EAB7FE7BD2D77147CF0DD76F7D64E40D4EDF2DC8972A21969D618`，PVE 端文件已复核一致。
- PVE 本地 whole 使用 512 MiB 镜像和 `127.0.0.1:10712`，Tauri 自动挂载为 `Disk 1 / F:`；服务停止后 Tauri、磁盘、卷和 target 均保留，服务重新启动后重新建立连接，盘符和卷保持稳定。
- Linux 公网 whole 使用 `/work/yumedisk-public-smoke` 下的 1 GiB 镜像和 `0.0.0.0:10711`，PVE 通过 `sxjc1.staticplant.top:10711` 自动挂载为 `Disk 1 / F:`。
- Linux whole 被终止期间 Tauri PID `844` 保持响应，公网磁盘与 `F:` 仍存在；UI 截图确认卡片显示“重连中”，主状态没有变成“无效”。服务恢复后，重连 badge 消失，卡片回到“已挂载”。
- 公网 16 MiB 写入文件在服务端重启后读取成功，源和目标 SHA-256 均为 `080ACF35A507AC9849CFCBA47DC2AD83E01B75663A516279C8B9D243B719643E`。
- 服务端重启后的日志显示重新建立了客户端连接；恢复流程由现有 network-core 继续完成 `auth -> open -> describe`，未使用 UI 重扫或重新添加磁盘。

### 2.5 联调中保留的边界

- 带缓存配置的离线新文件复制被本地 cache 接收并快速完成，不能证明未缓存网络 I/O 在 availability gate 中挂起后恢复；network-core 和 Tauri 单元测试已有覆盖，但本轮实机没有形成可独立判定的未缓存挂起请求。
- 重连期间停止 Tauri 后，首次 8 秒检查点仍能看到进程和 `F:`，随后约 17 秒内完成退出和盘符清理。它满足当前“有界退出”观察，但尚未建立更严格的退出时限承诺。
- 本轮 whole 的标准启动日志没有单独打印前后 `backend_id`，因此只能确认同一 `remote_disk_id`、容量、文件系统和连接恢复，不能把 backend 身份变化作为独立实机证据归档。

## 3. 工作内容

### 3.1 准备当前版本和测试配置（已完成）

- 在本机分别构建 `network-core`、`tauri-client`，确认构建命令和产物来自当前提交。
- 记录 commit、产物文件大小和 SHA-256。
- 通过联调文档规定的 HTTP 分发入口把产物传到 PVE Win10。
- 在 PVE 下载后再次核对文件大小和 SHA-256，旧产物校验不一致时先替换，禁止直接测试不确定版本。
- 检查 PVE 用户家目录下 `.yumedisk` 的自动挂载配置，只保留本轮明确使用的测试盘。
- 确认 PVE Conda 环境为 `conda 0`，不直接修改 `base`。

### 3.2 PVE 本地 whole server 对照测试（已完成）

- 按联调文档在 PVE 上用交互式终端启动本地 whole server。
- 启动 Tauri，确认自动挂载、盘符、target_id 和初始卡片状态。
- 停止服务端，等待卡片出现“重连中”，记录主状态和 target_id。
- 重新启动服务端，等待恢复完成，确认 badge 消失并执行小文件读写校验。
- 轮流覆盖已挂载盘、未挂载 live session 盘、缓存路径和直通路径。
- 独立执行一次重连期间关闭 Tauri，确认进程能收束退出。

### 3.3 Linux server 公网断线测试（已完成）

- 在 `linux_server-root` 上使用交互式终端启动 `gateway/whole`，端口严格以联调文档和现场探测结果为准。
- PVE Win10 连接公网服务端，确认连接地址、自动挂载和初始盘状态。
- 通过停止服务端进程制造断线，再启动同一服务端实例，观察自动恢复。
- 记录服务端停止、启动、客户端断线、reconnecting、恢复 online 和第一次成功 I/O 的时间戳。
- 重复至少一轮无负载断线和一轮有读写负载断线；公网大文件只使用小规模测试数据，避免无意义地消耗远端存储和带宽。
- 结果需要回传本机并校验 SHA-256，截图通过 PVE HTTP server 回传后再在本机查看。

### 3.4 收集并归档验收证据（主体已完成）

- 保存当前 Tauri 构建 commit、版本、文件大小和 SHA-256。
- 保存脱敏后的 `.yumedisk` 摘要、目标服务器地址和实际监听端口。
- 保存每个逻辑盘断线前后的 `local_disk_id`、`remote_disk_id`、`backend_id`、target_id、主状态和 reconnecting 状态。
- 保存读写请求的开始、等待、恢复、完成时间和内容哈希。
- 保存 Tauri 退出、拔出、删除场景的进程和 target 清理结果。
- 保存初始、断线中、恢复后和终态场景的 UI 截图。
- 完成每个子场景后把事实写入当天 `docs/progress/YYYY-MM-DD.md`，并在 TODO 中删除已经完成的测试项。
- 本轮证据已写入 `docs/progress/2026-08-30.md`；未缓存网络 I/O 的独立现场证据、backend_id 前后值和关闭严格时限仍按 2.5 记录。

## 4. 实现细节

### 4.1 断线测试时序

```text
启动服务端
  -> 启动 Tauri
  -> 自动挂载并记录初始快照
  -> 停止服务端
  -> 观察 mounted/unmounted + reconnecting
  -> 启动同一服务端
  -> 等待 auth/open/describe 完成
  -> 观察 badge 消失
  -> 执行读写和内容校验
```

### 4.2 状态检查口径

- 不能用 `online == false` 单独推断重连中。
- 重连中必须同时满足逻辑 session 仍存活且底层 `DiskSession` 处于 recovering/reconnecting。
- `mounted` 期间 target_id 不应因物理 connection 更换而变化。
- backend_id 只记录和对比，不作为服务端重启后的稳定逻辑身份。
- 发生 terminal 错误后，检查 invalid reason、session 是否移除、media 是否释放以及 badge 是否清除。

### 4.3 读写检查口径

- 读写测试必须记录操作范围、长度、开始时间、服务端停止时间、恢复时间、完成时间和最终哈希。
- 使用固定 offset 和固定内容做写入校验；不能把“请求返回成功”当作内容一致性的全部证据。
- 缓存盘要分别观察前台请求、本地 cache 接收、后台 flush 和远端恢复后的最终结果。
- 断线期间如果 I/O 挂起是预期行为，不要通过重扫或重新挂载绕过等待链。

### 4.4 共享连接检查口径

- 同一 `server_url` 的多个逻辑盘应只创建一个物理 runtime 和一个 reconnect worker。
- 不同 `server_url` 的服务端故障必须互相隔离。
- 新 connection 的 generation 发布后，旧 connection 的迟到 disconnect、response 和 notice 不得覆盖新状态。

### 4.5 结果传输口径

- PVE 回传文件前启动交互式 HTTP server：

  ```powershell
  python -m http.server 10402 --bind 0.0.0.0
  ```

- 本机使用 `http://sxjc1.staticplant.top:10402/<path>` 下载。
- 每次下载后核对 HTTP 状态、文件大小和 SHA-256。
- 截图和日志放在独立结果目录，避免把旧轮次文件混入当前结论。

## 5. 问题约束

### 5.1 产品和协议约束

- 不修改协议 wire format、命令、字段、状态码和服务端恢复握手。
- Tauri 所有正式网络盘默认自动重连，不增加用户配置开关。
- 物理 connection 可以更换，逻辑 session、remote_disk_id 和本地盘配置不能因此丢失。
- 无协议去重能力时，不把跨连接重发宣称为通用 exactly-once；固定 offset 覆盖写只按已有语义验证。

### 5.2 环境约束

- 测试对象是 PVE Win10 上的 Tauri 和服务端，不用本机启动 server 代替 PVE 验收。
- Linux 服务端运行常驻任务必须使用 `linux_server-root` 交互式终端。
- PVE 的常驻任务也使用交互式终端；一次性查询才使用 execute。
- 大文件优先使用 `fallocate`/`fsutil` 快速分配，禁止用 `dd` 做慢速全盘填充。
- 远端存储有限，公网场景只使用小规模测试数据。

### 5.3 安全和清理约束

- 修改 `.yumedisk` 前先读取并确认目标文件，不能误改其他磁盘配置。
- 格式化磁盘前必须确认盘符和容量，禁止把测试操作作用到宿主系统盘。
- 测试结束清理 Tauri、server、HTTP server 和压测进程，但不能误杀 MCP runner 或文件分发服务。
- 日志、截图和测试文件回传前检查是否包含领盘码等敏感材料。

## 6. 开发原则

本阶段严格遵循 `docs/development/development-principles.md`、`docs/development/runtime-structure.md` 和 `docs/development/workflow.md`。

### 6.1 极简核心原则

- 真实联调只验证自动重连最小闭环，不为测试临时添加第二套重连路径或额外配置模式。
- 优先使用现有 `GatewayRuntime`、`ReconnectSession`、`DiskSession`、Backend 和联调工具。

### 6.2 激进更新原则

- 正式网络文档只保留当前 recoverable/terminal 分流，删除“断线即 invalid”和“只能 rescan 恢复”等旧语义。
- 不为旧的手动重扫恢复模型保留长期双轨入口。

### 6.3 单一真实来源原则

- 物理 connection、generation 和重连推进权归 `GatewayRuntime`。
- 逻辑 session 的 binding、等待 I/O 和取消状态归 `ReconnectSession`/`DiskSession`。
- Tauri 只装配和消费 runtime 状态，前端只展示后端快照，不自行推导连接状态。

### 6.4 边界闸口原则

- recoverable/terminal 分类在 network-core 到 Tauri 的事件边界完成。
- 所有业务 I/O 经过 `DiskSession` availability gate。
- auth/open/describe 恢复经过 runtime 的 control lane。
- 关闭、拔出和删除先进入 closing/cancel，再清理 target、media 和 session。

### 6.5 结构重构与层次依赖原则

- 不在 Tauri 复制 network-core 的 transport、协议、连接或重连实现。
- 后续若增加新的恢复观测或测试工具，先确认职责归属和目录边界，再接入现有层次。
- 常驻 worker 必须有明确唤醒、stop 和资源释放路径。

### 6.6 删除优先、测试覆盖和文档跟随原则

- 已经被当前模型替代的旧清理分支和测试口径应直接删除，不叠加兼容桥。
- 每个真实故障窗口都要有可复核证据，不能只验证 happy path。
- 代码、正式文档、progress 和当前 TODO 必须同步反映同一事实；当前 TODO 只保留未完成的联调项。

## 7. 测试和联调说明

### 7.1 推荐执行顺序

1. 构建并校验当前 Tauri 产物。
2. 分发到 PVE Win10，校验 PVE 上的 SHA-256。
3. 配置并确认自动挂载。
4. 先完成 PVE 本地 whole server 对照测试。
5. 再完成 Linux server 公网小流量断线测试。
6. 回传结果、分析证据并更新 progress。

### 7.2 每轮最小场景

- 初始在线和自动挂载。
- 服务端停止后的“重连中”展示。
- 服务端恢复后的自动 auth/open/describe。
- 恢复后的读写内容哈希。
- 重连期间关闭 Tauri。
- 至少一轮终态错误或主动删除/拔出收束。

### 7.3 通过标准和本轮结论

- 当前构建产物和测试机器实际运行版本一致，并经过双端 SHA-256 校验。
- 可恢复断线期间，已挂载盘不掉 target、不变 invalid，卡片显示“重连中”。
- 服务端恢复后不需要重扫或重新挂载，盘符和 target 保持稳定，badge 正确消失。
- 服务端重启导致 backend_id 变化不影响恢复；稳定 metadata 不一致会明确进入 invalid。
- 挂起 I/O、cache flush 和直通 I/O 的行为符合当前 availability gate 设计。
- 关闭、拔出、删除能够打断重连和等待 I/O，且取消后不会复活。
- 本地 PVE 对照测试和 Linux 公网测试均有时间线、状态快照、哈希和截图证据。

本轮自动重连的核心验收通过：挂载保持、重连中 UI 展示、服务恢复后的连接恢复、恢复后读写哈希和进程最终退出均已在 PVE 本地及 Linux 公网场景验证。未缓存 I/O 的现场挂起/恢复、backend_id 独立前后值和关闭耗时的严格 SLA 不作为本轮已证明事实，后续若需要补强应单独设计测试观测，不能用带缓存复制结果替代。
