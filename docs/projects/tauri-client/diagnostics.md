# tauri-client 诊断日志

本文定义 `tauri-client` 内置 YDDR（YumeDisk Diagnostic Recorder）的用户操作、运行目录、隐私范围和 Windows 发布验证方法。诊断默认关闭，只在用户点击“开始生成日志”后创建 session。

## 1. 用户操作

复现问题时按以下顺序操作：

1. 启动待验证版本的 `tauri-client.exe`，打开“设置 -> 诊断”。
2. 确认状态为“未运行”，点击“开始生成日志”。
3. 等状态变为“正在生成”并显示本次实际日志目录后，再执行挂盘、读写、网络恢复或其他复现动作。
4. 问题发生后返回“设置 -> 诊断”，点击“关闭生成日志”。
5. 等状态恢复为“未运行”后，复制界面最后显示的整个 session 目录并打包发送；不要只挑选其中的文本文件。

Starting、Stopping 或命令执行期间按钮会禁用。关闭操作发现 provider 或 worker 仍有可清理资源时，后端会在同一次操作内自动执行一次有界 cleanup retry；两次都失败才显示“异常”。若状态仍为“异常”且界面允许“关闭生成日志”，应再次点击完成清理，再重新开始。每次重新打开设置页都会向后端重新查询状态，界面不会自行推导另一份 session 状态。

正常退出应用会执行有界 shutdown，但联测时仍优先手工点击“关闭生成日志”。手工关闭可以等待 provider、事件队列和文件写入完成，也能区分“正常完成的现场”与进程异常结束留下的现场。

## 2. 目录与文件

固定目录如下：

```text
~/.yumedisk/
├── yddr-winapi.dll
└── log/
    └── <本地时间>-<session-id>/
        ├── manifest.json
        ├── events-0001.bin
        ├── events-0002.bin ...
        ├── dictionary.bin
        ├── summary.txt
        └── complete.marker
```

- `yddr-winapi.dll` 是当前 EXE 内嵌资源释放出的同版本 observer，不是用户可替换插件。
- `manifest.json` 是 session、schema、provider、容量和最终统计的机器可读事实源。
- `events-*.bin` 是按大小轮换的事件文件；默认单文件上限为 64 MiB。
- `dictionary.bin` 保存栈、模块身份和公开字符串字典。
- `summary.txt` 是便于快速核对 session 数据与 dropped counter 的文本摘要。
- `complete.marker` 只会在所有 provider 停止、collector 排空并完成最终 flush 后生成。没有该文件的目录属于未完成的现场，仍应原样保留并发送，不能手工补 marker。

默认单 session 的事件容量上限为 512 MiB，字典容量上限为 64 MiB，其中事件区为晚发生事故独立保留 16 MiB，并为停止阶段的 coverage、session-final 和 complete 事件保留 2 MiB。普通区或事故区达到各自容量后只停止接收对应内容并累计独立 dropped/capacity 状态，不会互相挤占，也不会无限占满磁盘。应用不会自动上传日志，也不会自动删除旧 session；问题确认结束后可由用户删除不再需要的旧目录。

## 3. 记录内容与隐私范围

YDDR 记录以下诊断信息：

- 单调时间、进程/线程 ID、模块 basename、模块 hash/build/PDB identity 和用户态调用栈地址；
- WinAPI 类型、开始/结束时间、返回值、原始系统错误、请求/完成字节、pending/completion 关联、YumeDisk DeviceIoControl 命令号，以及进程内 handle、socket、overlapped 等数值身份；
- working set、private/commit、虚拟内存、page fault、handle/thread/heap 和进程 I/O 计数；
- recorder 队列、容量、轮换、丢弃和 provider 生命周期；
- 框架自身产出的数字化产品事件、关联 ID、事故和只读快照。宿主进程在本版本不自行接入产品观测点，业务路径不出现诊断调用。

观测入口不得写入文件内容、网络 payload、领盘码、认证 token、密码、服务器地址、disk ID 或业务文件绝对路径。模块路径只用于本进程内计算 hash，日志公开 basename 和 identity；WinAPI observer 只记录指针/handle 等数值。对 `0x222402` 也只以 SEH 保护读取固定头中的单个命令号，不记录 token、disk ID、路径或命令后的 payload。

日志仍包含进程布局、调用栈、错误时序和资源使用等内部信息，应按故障诊断材料处理：只发送给维护人员，不上传公开论坛；对外转发前保留目录结构，不使用文本编辑器改写二进制文件。

## 4. 框架装载与启动链

Windows 发布产物将 `windows/yddr` 构建出的 `yddr-winapi.dll` 作为字节资源编入 `tauri-client.exe`。主实例通过命名 mutex 确认后、Tauri Builder 启动前，宿主按以下唯一顺序安装诊断框架：

1. 从当前用户家目录解析唯一的 `~/.yumedisk/` 根目录；`client.json`、诊断 DLL和日志根目录都从该入口派生。
2. 比较内嵌 DLL与 `~/.yumedisk/yddr-winapi.dll` 的 SHA-256。
3. hash 相同时直接复用目标文件，不执行写盘；文件缺失或 hash 不同时，在同目录写入临时文件、同步落盘、原子替换并再次校验。
4. 从固定目标路径加载 DLL，完成 ABI 初始化并确认 observer 处于 `Initialized`。
5. 以 `~/.yumedisk/log/` 为日志根目录安装进程唯一的 YDDR manager，并确认 manager 保持 `Stopped`。

安装完成后 manager 仍保持 `Stopped`，不会仅因应用启动而创建诊断 session。只有设置页执行“开始生成日志”后才启动 Process/WinAPI provider并写入 `~/.yumedisk/log/<time>-<session-id>/`；次实例只向主实例投递协议参数，不部署或加载 DLL。

构建必须使用：

```powershell
pnpm tauri build --no-bundle
```

构建脚本会按 Cargo profile 构建匹配的 `yddr-winapi.dll` 并嵌入最终 EXE。联测必须重新核对 EXE 和释放后 DLL的 SHA-256，不能使用旧构建产物。

## 5. 运行时与设置控制

产品级诊断语义统一由 `windows/yddr/product` 提供，当前由 `rust-cli` 消费：它复用 Backend、network-core、cache 和 mount 的中立数字快照，以及 operation/request 关联、I/O span、transport/session 故障和 drop decision 映射。Tauri 宿主不链接该适配层，只做框架层装载，不复制底层现场实现。

`tauri-client` 进程内只有一个诊断 runtime。它持有唯一 `DiagnosticSessionManager` 和 `~/.yumedisk/log/` 根目录，并提供三个 Tauri 命令：

- `query_diagnostic_status`
- `start_diagnostics`
- `stop_diagnostics`

设置页“诊断”Tab 只展示后端返回的状态快照，包括状态、开始时间、实际 session 目录、失败信息和当前允许执行的动作。前端不自行推导第二份诊断状态；每次重新打开设置页都重新查询后端。Starting/Stopping 和命令执行期间禁止重复操作，Failed 状态根据 `cleanupRequired` 选择重新开始或重试关闭。

`tauri-client` 自身不再插入任何产品观测点。它只装载框架：Process/WinAPI observer、唯一的 `DiagnosticSessionManager` 和 session 生命周期事件都由框架自身覆盖，宿主不注入业务级 stage、incident 或 matrix 快照。`diagnostics` 模块因此只剩装载、控制与 DTO 三件事，`workflow::network_draft` 等业务路径不再出现诊断调用。停止态插点只经过统一 generation disabled 判断，不创建 session 或文件。

stop 只停止当前 session；DLL 在进程内保持加载，后续 start 复用同一 observer。应用运行期间不执行 `FreeLibrary`，避免卸载仍可能被产品模块 IAT 引用的 observer。

正常退出通过 Tauri `RunEvent::Exit` 执行有界 shutdown。停止先拒绝新事件，再完成已有 lease、provider final event、最终快照和 store 写入；若 cleanup 尚未完成，manager 保留可重试状态，不把未完成的 session 伪装成 complete。

provider、incident、sampler 和容量规则见 [YDDR 运行时](../yddr/runtime.md) 与 [容量与聚合](../yddr/capacity.md)。

## 6. Windows 构建与发布校验

无 bundle 构建固定从 `windows/tauri-client` 执行：

```powershell
pnpm tauri build --no-bundle
```

`src-tauri/build.rs` 会直接构建 `windows/yddr/native/winapi` 的同一份源码，按 Cargo profile 选择 Debug/Release，并使用静态 MSVC runtime。成功后 DLL 通过 `include_bytes!` 进入 EXE，不维护第二份手工复制资源。

每次分发前必须完成以下校验：

1. 确认本次构建日志实际执行了 YDDR CMake build，且 `tauri-client.exe` 来自当前源码和 Release profile。
2. 记录 `src-tauri/target/release/tauri-client.exe` 的大小与 SHA-256。
3. 记录本次 Cargo `OUT_DIR/yddr-winapi-build/Release/yddr-winapi.dll` 的大小、ABI 和 SHA-256；`target` 下可能残留多个旧 build 目录，不能只按文件名随意选择。
4. 将 EXE 分发到目标机后再次计算其 SHA-256，必须与本机构建一致。
5. 启动主实例后检查实际加载路径为 `~/.yumedisk/yddr-winapi.dll`，并确认该文件 SHA-256 与本次内嵌 DLL一致。
6. 连续重启一次；hash 相同时 DLL创建时间和最后写入时间应保持不变，证明走的是复用路径。
7. 在设置页完成一次 start/stop，确认 session 有 `complete.marker`、provider 为 stopped、coverage 无 unknown/failed，并检查 dropped/capacity 状态。

常用 hash 命令：

```powershell
Get-FileHash .\src-tauri\target\release\tauri-client.exe -Algorithm SHA256
Get-FileHash "$env:USERPROFILE\.yumedisk\yddr-winapi.dll" -Algorithm SHA256
```

只有 EXE、构建期 DLL、目标机 EXE 和运行时释放 DLL都能对应到同一次构建时，才可用于用户机问题复现。
