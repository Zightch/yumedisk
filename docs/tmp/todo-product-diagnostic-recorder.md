# YDDR 产品诊断记录器收束 TODO

进度归档见 [docs/progress/README.md](../progress/README.md)。本文只保留当前未完成工作。

## 1. 目标要求

### 1.1 低侵入地保留真正故障现场

- YDDR 必须持续覆盖产品通用的 WinAPI、调用栈、模块、进程资源、应用 trace、统一 incident 和 snapshot，不依赖某一版业务实现才能工作。
- 记录器开启后不能改变被观测 API 的返回值、last-error、pending/completion、取消、线程调度和退出语义；诊断失败不能反向触发磁盘掉盘、网络断开或业务失败。
- 正常运行至少支撑 20 至 30 分钟真实读写压力，不得因高频 readiness、wait、pending/completion 或抓栈在数分钟内耗尽 512 MiB 容量。
- 正常高频路径保留精确聚合统计和有界样本；真实失败、非预期长尾、事故边界及事故窗口保留足够明细，使日志体积与证据密度同时可控。

### 1.2 正确区分异步状态和故障

- Windows pending、WouldBlock、incomplete、取消竞态和 IOCP completion 必须按调用链解释，不得只看单个错误码开启 incident。
- 预期状态必须建立在 API、operation correlation、控制码和上下文均匹配的证据上；不得全局忽略 `997`、`995`、`STATUS_CANCELLED`、`STATUS_NOT_FOUND` 或其他可能代表真实故障的状态。
- WinAPI、Rust bridge、离线解码和报告对事件 flags、优先级和 incident 语义保持一致，避免原生层判为正常而宿主层再次判为故障。

### 1.3 保证晚发生事故可记录

- 普通事件容量耗尽后，真实 incident 的 start、关键事件、snapshot、summary 和 session final 仍必须拥有独立、明确、有界的落盘空间。
- incident 留存不能依赖普通队列剩余容量，也不能挪用只为 stop/finalization 准备的最终收束空间。
- 容量分区、拒绝原因和丢弃计数必须能从 manifest、summary 和离线工具中验证。

### 1.4 补齐 YumeDisk 设备命令语义

- 对 `IOCTL_YUMEDISK_APP_COMMAND(0x222402)` 安全读取并记录经过审查的命令号，使心跳、读 slot、写 slot、事件 slot 等控制路径可在 WinAPI 时间线上区分。
- 只记录命令、长度、状态、correlation 和时延；不得记录 token、disk ID、路径、payload、文件内容或其他敏感数据。
- 非 YumeDisk IOCTL、缓冲区不足、非法指针和未知命令保持通用观测语义，hook 不因诊断读取导致异常或改变调用结果。

### 1.5 收束产品代码

- 完成记录器验收后，删除 `tauri-client` 业务路径中为本轮调查临时加入的产品观测插点和依赖。
- 保留内嵌 YDDR DLL部署/复用、进程与 WinAPI provider、设置页“开始生成日志/关闭生成日志”、状态查询和有界退出收束。
- `rust-cli` 继续保留完整产品观测能力，作为后续明确问题的开发联调宿主。

## 2. 当前现状

### 2.1 已成立的记录器基线

- `windows/yddr` 已有统一 session manager、recorder、collector/store、ProcessObserver、WinAPI observer、stack/module 映射、incident coordinator、snapshot registry 和离线解析工具。
- `rust-cli` 可选加载同目录 `yddr-winapi.dll`；`tauri-client` 从资源部署到 `~/.yumedisk/yddr-winapi.dll`，相同 SHA-256 直接复用，并通过设置页动态 start/stop。
- 普通快速 wait/sync 已有固定桶聚合、每 1024 次明细采样和 scanner/stop flush；provider 停止顺序、finalization buffer 和 final reserve 已有自动化覆盖。
- Mio AFD poll 已使用 `IO_STATUS_BLOCK*` 主键、`ApcContext` completion key 和取消意图关联同一 operation。已关联的 AFD 正常取消带 `EXPECTED`，不再触发 incident；其他同码错误不受影响。

### 2.2 目标用户机证据

- 最新用户机 session 正常运行且未掉盘，心跳约每秒一次，最大间隔约 `1.0201s`；数据 slot 存在秒级长尾，但没有阻塞 AppKernel 心跳线程。
- 该 session 在约 134 秒内产生约 222 万个落盘事件并耗尽 512 MiB 普通容量，之后约 1203 万个事件被拒绝，说明当前记录强度本身足以产生明显探针效应。
- 误报 AFD incident 已收束，但即使去掉五秒事故窗口放大，正常 readiness 周期中的 AFD poll submit、cancel、IOCP completion、`recv/WSAGetLastError` 等仍可能在长时间压力下持续放大。

### 2.3 尚未收束的结构缺口

- 高频 readiness 事件目前跨多个 API分别记录；pending/completion/native status 默认禁止聚合，部分正常 WouldBlock/错误查询仍会抓栈，尚未形成一次 readiness 周期的有界观测口径。
- 普通容量写满后，normal 和 critical 事件都会被容量闸口拒绝；现有 final reserve 只保护 stop/finalization，无法证明晚发生真实 incident 一定可落盘。
- `DeviceIoControl/NtDeviceIoControlFile` 已记录控制码和长度，但尚未安全解析 `IOCTL_YUMEDISK_APP_COMMAND` 输入头中的命令号，无法直接区分 heartbeat、PostReadSlot、PostWriteSlot 和 PostEventSlot。
- 当前 `tauri-client` 仍保留本轮调查专用的 connection/session/I/O/cache/transport/drop/AppKernel 产品插点和 `yddr-product` 依赖，尚未执行最终生产代码清理。

## 3. 工作内容

### 3.5.1 治理 readiness 与正常 WinAPI 事件洪水

1. 以一次正常 readiness 生命周期为单位统计实际事件来源，明确 AFD poll submit、取消、IOCP completion、`recv/send` WouldBlock 和错误查询之间的关联边界。
2. 扩展现有固定容量聚合器，按 API、结果类别、必要控制码和预期状态建立有界桶；正常高频事件进入聚合并周期输出精确 count、总耗时、最大耗时和样本，真实错误、未知状态和非预期长尾保留明细。
3. 收紧抓栈条件：pending、WouldBlock、incomplete、已关联取消和普通错误查询不因返回形式看似失败而强制抓栈；只有真实故障、显式请求、非预期长尾和有效 incident 窗口抓栈。
4. 保证 hook 热路径不分配堆内存、不执行日志 I/O、不等待无界锁；聚合锁竞争时使用明确的有界退化策略并计数，不把竞争放大成全量日志。
5. 新增真实 Mio loopback 和 readiness 压力测试，验证计数守恒、样本有界、真实错误不被聚合、stop 后残余桶全部 flush，且事件量不随调用次数线性无界增长。

验收：修复后的同类压力不再由正常 readiness 产生持续抓栈和五秒明细洪水；自动化可证明正常链有界、错误链完整、hook 语义不变。

### 3.5.2 建立独立 incident 容量留存

1. 在 collector/store 的唯一容量闸口增加独立 incident reserve，明确普通区、incident 区和 finalization 区的用途、上限和拒绝顺序。
2. 只有带有效 incident ID 的 start、关键事故事件、snapshot 和 summary 可使用 incident reserve；普通 critical 事件不能借优先级占用该空间。
3. 普通容量耗尽后继续记录一次完整事故链，同时保持总磁盘占用严格有界；incident reserve 自身耗尽时记录唯一、可解析的容量状态。
4. 增加“先写满普通区，再触发事故”的确定性测试，覆盖事件、dictionary、snapshot、summary、manifest 统计和 complete marker。

验收：晚发生事故不再因普通日志先写满而完全失去现场，final stop 空间也不会被事故流量挤占。

### 3.5.3 补充 YumeDisk DeviceIoControl 命令观测

1. 在 DeviceIoControl 观测边界识别 `0x222402`，使用 SEH 保护的定长读取检查输入长度并提取 `YUMEDISK_HEADER.Command`。
2. 为 heartbeat=`6`、PostReadSlot=`20`、PostWriteSlot=`21`、PostEventSlot=`27` 保留原始命令号，不复制业务协议状态机，也不解析或记录后续 payload。
3. 让 Win32 submission、native submission、completion 和 wait correlation 能携带同一命令语义；未知命令仍可按数字离线分析。
4. 用合法头、短缓冲区、不可读指针、未知命令、同步完成和 pending completion 覆盖安全性与关联测试。

验收：日志可直接区分心跳和数据 slot 命令，诊断读取在所有边界下均不影响原 API 行为。

### 3.5.4 完整回归与长时间验收

1. 运行 YDDR Rust 全量测试、原生 Debug/Release 构建与 CTest、无豁免 Clippy、格式和 ABI/coverage 检查。
2. 在 `rust-cli` 先执行 disabled/enabled 对照和至少 20 至 30 分钟的 readiness、网络与文件混合压力，统计事件速率、抓栈量、日志增长、CPU/内存和 dropped 状态。
3. 在 `vm_win11` 验证旁置 DLL加载、Tauri 内嵌 DLL替换与同 hash 复用、设置页 start/stop、session complete、coverage `unknown=0/failed=0` 和进程无残留。
4. 更新离线分析文档、日志字段说明、容量边界和开销基线；确认用户拿到单一正确 Release 产物。

验收：长时间压力下日志不提前写满、真实 incident 有容量、停止可恢复、所有 provider 和文件完整收束，且没有新增业务掉盘或明显探针效应。

### 3.7 清理 tauri-client 生产业务观测插点

1. 删除 Tauri 业务路径中的 application/connection/session/I/O/cache/transport/drop/AppKernel event、span、incident、inline snapshot 和业务 snapshot registration。
2. 删除 Tauri 对 `yddr-product` 的生产依赖及仅为插点引入的字段、锁和适配；`windows/yddr/product` 保留给 `rust-cli`。
3. 保留 YDDR 资源 DLL构建、SHA-256 部署/复用、ABI 初始化、Process/WinAPI provider、manager、设置页动态 start/stop、状态查询和退出 shutdown。
4. 通过源码依赖审计、事件解码、Tauri Release 构建和 VM 启停验证，确认生产 session 只包含框架/provider 和设置启停生命周期记录，挂载、读写、重扫和断连行为不变。

验收：`tauri-client` 主程序不再包含本次调查专属业务观测逻辑，但普通用户仍可在设置页生成完整 YDDR 框架日志。

## 4. 开发原则约束

### 4.1 极简核心与删除优先

- 每一步只收束一个真实缺口：先事件洪水，再事故容量，再设备命令，最后整体验收和 Tauri 插点清理。
- 复用现有 pending table、聚合器、recorder、collector、store 和 schema，不建立第二套 readiness logger、incident writer 或专用日志格式。
- 旧的全量抓栈/全量明细行为一旦被有界模型替代就直接删除，不保留 profile 开关或兼容双轨。

### 4.2 单一真实来源与边界闸口

- pending table 是异步 operation 主键、completion key、取消意图和 correlation 的唯一状态源。
- native observer 是系统返回值是否属于预期异步状态的唯一判定点；Rust bridge 只消费明确 flags，不重新猜测系统调用语义。
- collector/store 是普通、incident、finalization 容量的唯一决策点；provider 和 hook 不自行判断磁盘剩余量。
- DeviceIoControl 输入只在 hook 边界做一次安全、定长、隐私审查后的解析，内部模块不重复读取用户缓冲区。

### 4.3 运行时与低侵入约束

- hook 内禁止堆分配、日志 I/O、PDB、普通阻塞锁、业务回调和无界循环；失败退化必须有界且可统计。
- recorder/collector 的批量 drain、scanner 聚合 flush 和 stop 收束必须有明确 owner、唤醒、停止条件和 deadline。
- 诊断队列满、文件失败、容量满、符号化失败和 provider 失败只改变诊断状态，不传播为业务 I/O 错误。
- 不通过 sleep 碰运气验证竞态；取消/完成、容量耗尽和 stop 竞争使用真实 API配合 barrier、事件或可控 workload。

### 4.4 测试与文档跟随

- 每次修改 pending/completion、聚合、优先级、容量和 stop 行为，都同时验证原始 API 返回值、last-error、correlation、丢弃统计和文件收束。
- 测试既证明正常高频链被压缩，也证明真实错误不会被采样或聚合掩盖。
- 每完成一个子步骤，立即归档到当日 `docs/progress`，更新正式行为文档，检查 `.gitignore`，提交并按工作流单步停止。
- 当前 TODO 只保留未完成内容，不回填实现过程或已完成历史。
