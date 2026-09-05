# Tauri 网络运行时矩阵迁移 TODO

本文件只保留当前尚未执行的验收工作。已完成实现与本地自动验收归档在
[`docs/progress/2026-09-05.md`](../progress/2026-09-05.md)，当前实现口径以
[`docs/projects/tauri-client/network.md`](../projects/tauri-client/network.md) 为准。

## 1. 目标要求

- 在正式 PVE Win10 上完成 `tauri-client` 矩阵运行时的自动实机验收，证明断线期间挂载、盘符、
  Backend target 和进行中的无缓存 I/O 均保留，服务恢复后原 I/O 能继续完成且文件哈希一致。
- 自动验收通过后，把
  [`tauri-network-runtime-manual-test-matrix.md`](./tauri-network-runtime-manual-test-matrix.md)
  交给用户执行，覆盖添加、导入、重扫和自动重连之间的冲突与并行窗口。
- 本轮停点在实机联调和人工测试开始之前；未取得真实环境证据前，不把这两项标记为完成。

## 2. 当前现状

- 尚缺当前 release 产物在正式 PVE Win10 上的来源核对、自动挂载、服务端断线/恢复、续写、回读、
  SHA-256 和有界退出证据。
- 尚缺用户对添加、导入、重扫、自动重连四类操作矩阵的 UI 与冲突结果确认。
- PVE 自动验收或人工矩阵若暴露失败，应先保存当前产物哈希、完整操作时间线和服务端/客户端现场，
  再决定是否重新进入代码修改；不能在证据不足时凭现象猜测修复。

## 3. 工作内容

### 3.1 PVE 自动实机验收

- 严格按 `docs/development/joint-debugging-environment.md` 使用正式
  `pve-2500k-scnc-vm_win10`，本地 server 验证也在 PVE 上执行，不使用临时替代主机。
- 分发前记录代码提交、`tauri-client.exe` 大小和 SHA-256；PVE 下载后再次核对，确认没有运行旧产物。
- 直接修改并复核 PVE 用户家目录 `.yumedisk/config.json`，使用无缓存网络盘和自动挂载；启动 Tauri
  后确认卡片、target、盘符与配置一致。
- 在大文件写入尚未完成时停止 PVE 本地 whole，确认 Tauri、Windows 盘、target 和写入进程保留，
  且 I/O 等待而不是失败；恢复 whole 后确认原写入继续完成。
- 比较源文件与盘内文件的大小和 SHA-256，再执行恢复后的新读写；补同 endpoint 双盘或不同 endpoint
  隔离检查，并验证重连期间终止 Tauri 可以有界退出。
- 保存测试时间线和必要日志，清理本轮进程、端口、target 与临时文件，把结论归档到当天 progress。

### 3.2 人工冲突矩阵

- 自动实机验收通过后，将人工矩阵交给用户，明确测试输入 `A/A-duplicate/B/C` 与 endpoint `E1/E2`。
- 用户依次验证自动重连 + 重扫、自动重连 + 添加/导入、重扫 + 添加/导入/删除、添加 + 导入、重复
  添加/导入、backend 冲突、不同 endpoint 并行和失败后重试。
- 每个用例核对三态主状态、“重连中”辅助字段、盘符、持久化配置、logical session、Backend target
  和物理连接数量；失败用例不得依赖退出 Tauri 才能恢复操作。
- M01 或 M02 同时执行持续写入，服务恢复后校验大小与 SHA-256，排除只恢复 UI 或盘符而未恢复数据面。
- 人工结果由用户确认；发现问题时按失败用例编号、操作顺序和现场证据重新建立下一轮 TODO。

## 4. 开发原则约束

- 遵循 `docs/development/development-principles.md`、`docs/development/runtime-structure.md`、
  `docs/development/workflow.md` 和 `windows/tauri-client/AGENTS.md`。
- 测试只使用本轮明确产物和确认过的非系统盘，不误格式化磁盘，不误杀 MCP runner、文件分发服务或
  无关进程。
- 不因联调便利引入第二套 connection/session 状态，不修改协议或服务端，不通过前端镜像状态掩盖
  network-core 真状态。
- 验收失败先保留证据并定位唯一边界；修复后重新执行受影响自动测试、release 构建和对应实机用例。
- 已完成事实只进入 progress 和正式文档；本 TODO 在两类验收完成后清空或轮换，不保留历史过程。
