# Windows API 外置诊断工具

本工具用于在不修改 `rust-cli`、`tauri-client`、`network-core` 生产代码的前提下，观测 Windows 用户态 I/O 调用。启动器先以挂起状态创建目标进程，注入 `yumedisk-winapi-diagnostic.dll`，等待 DLL 明确报告 hook 已就绪，再恢复目标主线程。注入或 hook 初始化失败时，目标进程会保持挂起并被终止，避免把“实际没有观测到任何 API”的运行误当成有效证据。

当前只构建 x64 版本，用于 x64 的 `rust-cli` 和 `tauri-client`。

## 构建

```text
cmake -S tools/windows-api-diagnostic -B tools/windows-api-diagnostic/build -G "Visual Studio 17 2022" -A x64
cmake --build tools/windows-api-diagnostic/build --config Release
```

Release 目录包含三个产物：

- `yumedisk-diagnostic-launcher.exe`：挂起创建、注入、就绪握手和目标进程托管。
- `yumedisk-winapi-diagnostic.dll`：API 观测、固定容量事件环和独立日志线程。
- `yumedisk-nt-pending-probe.exe`：用于验证 NT 原生 pending/完成链的可控命名管道实验。

注入 DLL 使用静态 MSVC runtime，不要求在目标程序旁额外放置 VC runtime DLL。

## 启动方式

```text
yumedisk-diagnostic-launcher.exe <目标程序.exe> <日志目录> [目标程序参数...]
```

Tauri 客户端仍遵守现有启动参数约定。第一个空字符串是有意保留的空协议参数：

```text
yumedisk-diagnostic-launcher.exe tauri-client.exe C:\temp\yumedisk-log "" C:\temp\yumedisk-log
```

如果通过其他启动器注入，也可以使用环境变量 `YUMEDISK_WINAPI_DIAGNOSTIC_DIR` 指定日志目录。没有指定时，DLL 会回退到当前用户的临时目录。

## 观测边界

DLL 修改目标主程序及“与目标程序位于同一目录的应用 DLL”的导入表，并由低频扫描线程处理后续加载的应用 DLL。系统 DLL 和诊断 DLL 自身不会被修改。

当前观测范围包括：

- Winsock 同步与原生调用：`recv`、`send`、`WSARecv`、`WSASend`、`WSAIoctl`、`connect`、`shutdown`、`closesocket`。
- Winsock/Win32 完成路径：`WSAGetOverlappedResult`、`GetOverlappedResult`、`GetQueuedCompletionStatus`、`GetQueuedCompletionStatusEx`。
- 文件和设备调用：`ReadFile`、`WriteFile`、`ReadFileEx`、`WriteFileEx`、`DeviceIoControl`、`CancelIoEx`、`CreateFileW`、`CloseHandle`。
- NT 原生文件和设备边界：`NtReadFile`、`NtWriteFile`、`NtDeviceIoControlFile`、`NtCreateFile`、`NtOpenFile`、`RtlNtStatusToDosError`、`WaitForSingleObject`。
- 事故窗口内的错误获取：`WSAGetLastError`、`GetLastError`。

`ExitProcess` 以及目标程序导入的 UCRT `exit` / `_exit` 只用于在正常退出前清空已经捕获的日志，不改变目标退出码。工作线程初始化时会将 DLL 固定到目标进程生命周期，防止就绪后的工作线程落入已卸载代码。

正式入口只能使用配套启动器。启动器不会主动卸载 DLL，并且只有在工作线程完成自固定后才通过 ready 事件放行目标程序；不支持绕过启动器自行执行紧邻的 `LoadLibrary` / `FreeLibrary`，因为那会绕过就绪握手并重新引入初始化与卸载竞争。

本工具使用 IAT hook，不修改系统函数入口。以下调用仍在首版观测边界之外：

- 通过未被观测的 `GetProcAddress` 结果直接调用 API。
- 应用自行发起的直接 syscall。
- 未纳入 patch 范围的系统 DLL 内部调用。
- 内核态、KMDF/WDF 和驱动内部调用栈。

启动日志会记录 hook 数量以及正常退出 hook 是否安装成功，不能只看到目标进程启动就认定观测已生效。

## 当前 Rust Windows 实现对应关系

已按当前本机 Rust toolchain 源码核对诊断目标：

- `std::net::TcpStream` 的普通标量读写直接调用同步 `recv` / `send`。
- vectored socket 读写使用 `WSARecv` / `WSASend`，但传入的 `OVERLAPPED` 为 null，仍是同步调用契约。
- Rust 标准文件打开走 `CreateFileW`。
- Rust 标准文件同步读写直接调用 `NtReadFile` / `NtWriteFile`；若得到 `STATUS_PENDING`，会等待文件句柄，再读取 `IO_STATUS_BLOCK`，最后只转换真正的终态错误。

因此，用户机若出现“带非空 `OVERLAPPED` 的 `WSARecv` / `WSASend` 返回 997”，来源就不是当前 `std::net::TcpStream` 普通读写本身；如果出现 `NtReadFile` 的 259，则也不能把它和 Win32 997 混为同一件事。当前 hook 范围正是为了把这几条来源在线程、API 和完成路径上分开。

## 997 与 pending 的记录原则

本工具不会把 997 判成致命错误，也不会把错误注入回目标程序，更不会主动关闭 socket、取消 I/O 或改变超时。

对于带有效 `OVERLAPPED` 的 `WSARecv` / `WSASend`：

```text
SOCKET_ERROR + 997
    -> 操作已经成功提交
    -> OVERLAPPED 和 buffer 继续有效
    -> 等待完成通知
    -> 取得最终字节数和结果
```

诊断日志会关联提交 API、socket、`OVERLAPPED` 地址、请求字节数、完成 API、完成字节数、总等待时间，以及应用随后调用 `WSAGetLastError` 的位置。同步 `recv` / `send`，或没有 `OVERLAPPED` 的异步 API 如果返回 997，会被标记为“同步/缺失 OVERLAPPED 的异常 997”。

NT 层的 `STATUS_PENDING` 是 `0x103`（十进制 259），不是 Win32 997。当前 Rust Windows 文件同步读写实现会调用 `NtReadFile` / `NtWriteFile`；若返回 `STATUS_PENDING`，则等待事件或文件句柄，读取仍然有效的 `IO_STATUS_BLOCK`，最后只对真正的终态错误调用 `RtlNtStatusToDosError`。

诊断器按同样的链路关联：

```text
NtReadFile / NtWriteFile 返回 STATUS_PENDING
    -> 记录 IO_STATUS_BLOCK 与等待对象的关联
    -> WaitForSingleObject 完成
    -> 读取 IO_STATUS_BLOCK.Status / Information
    -> 必要时观察 RtlNtStatusToDosError 的映射结果
```

常规 `STATUS_PENDING` 只进入固定容量关联表，不会单独开启三秒事故窗口，也不会为每次正常 pending 强制抓栈和写日志。只有错误、真实 997、慢调用或已处于事故窗口时，才把完整事件写入固定容量事件环，以降低诊断器对原时序的影响。

## 日志内容与线程模型

hook 热路径只执行原始 API、必要的 QPC 计时、状态判断和固定容量入队。日志格式化、文件写入和 PDB 符号化全部由独立日志线程完成。

日志为逐行文本，主要字段包括：

- API、进程 ID、系统线程 ID、事故 ID。
- QPC 起止时间和调用耗时；启动记录同时保存 UTC FILETIME 与 QPC 采样点，用于和其他日志对齐。
- socket、handle、`OVERLAPPED` / `IO_STATUS_BLOCK` 地址。
- 原始返回值、Win32 error、Winsock error。
- 请求字节、完成字节、flags、control code 和关联时长。
- 用户态调用栈；有本地 PDB 时尽量符号化，没有符号时保留原始模块和地址。

真实 997 会开启三秒后续窗口，窗口内继续记录所选 API 和应用错误获取动作，从而还原“系统 API 返回 997 后，应用层又调用了什么、最终在哪里关闭或继续了 I/O”。目标正常退出时会补写提前结束的 `incident_end` 和 `diagnostic_stop`。固定事件环溢出时会累计 `dropped_events`，不会让生产线程同步等待日志磁盘。

用户态 DLL 无法提供内核栈。若证据最终指向驱动或内核 I/O，下一步应使用 ETW/WPR 或内核调试器，而不是根据用户态地址猜测内核行为。

## Winsock 997 冒烟实验

独立 TCP lab 可以验证真实的 overlapped 997 生命周期：

```text
yumedisk-diagnostic-launcher.exe ^
  tools\io-pending-lab\target\release\io-pending-lab.exe ^
  C:\temp\yumedisk-io-diagnostic ^
  --mode windows-overlapped --direction read --scenario delayed ^
  --pending-policy complete --delay-ms 150 --timeout-ms 1000 ^
  --payload-bytes 4096 --frames 1
```

目标程序输出应先出现 `WSARecv return=SOCKET_ERROR raw=997`，随后出现正常 completion。对应的 `yumedisk-winapi-*.log` 应包含 `WSARecv -> WSAGetLastError -> WSAGetOverlappedResult`、完成时延和调用栈，且最终以 `event=diagnostic_stop` 收尾。

## NT pending 冒烟实验

原生实验程序会创建 overlapped 命名管道，直接导入并调用 `NtReadFile`，稳定构造 `STATUS_PENDING`，然后等待指定事件并验证最终 `IO_STATUS_BLOCK`：

```text
yumedisk-diagnostic-launcher.exe ^
  yumedisk-nt-pending-probe.exe ^
  C:\temp\yumedisk-nt-diagnostic
```

目标输出应包含 `status=0x00000103`，随后是成功完成。实验最后还会故意调用一次 `RtlNtStatusToDosError(STATUS_PENDING)`，仅用于验证“NT 259 被显式映射为 Win32 997”时的 hook；这不是正常 Rust 文件 I/O 应采用的处理流程。

诊断日志应包含一条 `WaitForSingleObject` 记录，其 `note` 指向 `NtReadFile`，并带 pending 总年龄、最终 NT status 和完成字节数；随后还应出现独立的 `RtlNtStatusToDosError` 997 事故记录。
