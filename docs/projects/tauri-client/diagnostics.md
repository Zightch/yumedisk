# tauri-client 诊断日志

本文定义 `tauri-client` 内置 YDDR（YumeDisk Diagnostic Recorder）的用户操作、运行目录、隐私边界和 Windows 发布验证方法。诊断默认关闭，只在用户明确点击“开始生成日志”后创建 session。

## 1. 用户操作

复现问题时按以下顺序操作：

1. 启动待验证版本的 `tauri-client.exe`，打开“设置 -> 诊断”。
2. 确认状态为“未运行”，点击“开始生成日志”。
3. 等状态变为“正在生成”并显示本次真实日志目录后，再执行挂盘、读写、网络恢复或其他复现动作。
4. 问题发生后返回“设置 -> 诊断”，点击“关闭生成日志”。
5. 等状态恢复为“未运行”后，复制界面最后显示的整个 session 目录并打包发送；不要只挑选其中的文本文件。

Starting、Stopping 或命令执行期间按钮会禁用。关闭操作发现 provider 或 worker 仍有可清理资源时，后端会在同一次操作内自动执行一次有界 cleanup retry；两次都失败才显示“异常”。若状态仍为“异常”且界面允许“关闭生成日志”，应再次点击完成清理，再重新开始。每次重新打开设置页都会向后端查询真实状态，界面不会自行推导另一份 session 状态。

正常退出应用会执行有界 shutdown，但联测时仍优先手工点击“关闭生成日志”。手工关闭可以明确等待 provider、事件队列和文件收束完成，也能区分“正常完成的现场”与进程异常结束留下的现场。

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
- `summary.txt` 是便于快速检查完整性和 dropped counter 的文本摘要。
- `complete.marker` 只会在所有 provider 停止、collector 排空并完成最终 flush 后生成。没有该文件的目录属于未完整收束现场，仍应原样保留并发送，不能手工补 marker。

默认单 session 的事件容量上限为 512 MiB，字典容量上限为 64 MiB，其中事件区为晚发生事故独立保留 16 MiB，并为停止阶段的 coverage、session-final 和 complete 收束保留 2 MiB。普通区或事故区达到各自容量后只停止接收对应内容并累计独立 dropped/capacity 状态，不会互相挤占，也不会无限占满磁盘。应用不会自动上传日志，也不会自动删除旧 session；问题确认结束后可由用户删除不再需要的旧目录。

## 3. 记录内容与隐私边界

YDDR 记录以下诊断信息：

- 单调时间、进程/线程 ID、模块 basename、模块 hash/build/PDB identity 和用户态调用栈地址；
- WinAPI 类型、开始/结束时间、返回值、原始系统错误、请求/完成字节、pending/completion 关联、YumeDisk DeviceIoControl 命令号，以及进程内 handle、socket、overlapped 等数值身份；
- working set、private/commit、虚拟内存、page fault、handle/thread/heap 和进程 I/O 计数；
- recorder 队列、容量、轮换、丢弃和 provider 生命周期；
- 框架自身产出的数字化产品事件、关联 ID、事故和只读快照。宿主进程在本版本不自行接入产品观测点，业务路径不出现诊断调用。

正式观测入口不得写入文件内容、网络 payload、领盘码、认证 token、密码、服务器地址、disk ID 或业务文件完整路径。模块完整路径只用于本进程内计算 hash，日志公开 basename 和 identity；WinAPI observer 只记录指针/handle 等数值。对 `0x222402` 也只以 SEH 保护读取固定头中的单个命令号，不记录 token、disk ID、路径或命令后的 payload。

日志仍包含进程布局、调用栈、错误时序和资源使用等内部信息，应按故障诊断材料处理：只发送给明确的维护人员，不上传公开论坛；对外转发前保留完整目录结构，不使用文本编辑器改写二进制文件。

## 4. 框架装载语义

主实例在 Tauri Builder 启动前完成以下唯一装载链：

1. 从当前用户家目录解析 `~/.yumedisk/`。
2. 比较 EXE 内嵌 DLL 与 `~/.yumedisk/yddr-winapi.dll` 的 SHA-256。
3. hash 相同则直接复用，hash 不同或文件缺失则在同目录写临时文件、同步落盘、原子替换并复核 hash。
4. 从固定目标加载 DLL，校验 C ABI，并安装进程唯一的 Process/WinAPI provider 和 `DiagnosticSessionManager`。
5. manager 保持 `Stopped`；框架装载本身不创建 session，也不启动 recorder collector。

次实例只向主实例投递协议参数，不重复部署 DLL或安装 manager。stop 只停止当前 session；DLL 在进程内保持加载，后续 start 复用同一 observer。应用运行期间不执行 `FreeLibrary`，避免卸载仍可能被产品模块 IAT 引用的 observer。

## 5. Windows 构建与发布校验

正式无 bundle 构建固定从 `windows/tauri-client` 执行：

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
