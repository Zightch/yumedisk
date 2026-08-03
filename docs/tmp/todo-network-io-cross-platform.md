# TODO：997 问题、跨平台 Socket I/O 与 network-core 收束

> 状态：调查和修复进行中。
>
> 范围：用户机 `tauri-client` 现场、独立 `socket io lab`、Windows/Linux 网络 socket 语义，以及 `windows/network-core` 的同步 I/O、控制帧优先级和数据响应处理。
>
> 非目标：本 TODO 的 `socket io lab` 只测试 TCP socket，不测试文件、块设备、SCSI、KMDF、文件系统或磁盘驱动 I/O。用户机上出现的 997 如果最终来自文件/驱动异步 I/O，必须另按对应 API 的完成模型处理，不能直接套用网络 socket 结论。

## 1. 目标要求

### 1.1 总体目标

把用户机现场出现的 997 问题、socket I/O 实验结果和 `network-core` 当前实现统一到一套可验证的处理模型中，最终解决以下风险：

- 数据帧持续写入时，socket 读路径没有机会读取 heartbeat 或其他控制回应。
- 当前帧写到一部分后发生平台相关的暂时无进展，当前帧被错误丢弃或连接被错误关闭。
- Linux 的 `EAGAIN/EWOULDBLOCK` 和 Windows 的 `WSAETIMEDOUT/WSAEWOULDBLOCK` 被错误地当成同一种固定错误，或者被直接提升为网络失效。
- Windows 997 被错误解释为“本轮没有数据”“padding”或普通 `WouldBlock`，导致重复提交、丢失完成通知或错误断链。
- 控制处理、数据处理、业务 handler 和物理 socket 写入之间的边界不清，新的并发改动再次制造控制帧饥饿。

### 1.2 用户机 997 问题的目标

- 确定 997 的确切产生位置：网络 socket、Windows overlapped socket、文件 API、文件系统、KMDF/WDF 请求，还是其他异步 I/O 组件。
- 记录产生 997 时的 API、I/O 方向、句柄或 socket、同步/非阻塞/overlapped 模型、请求标识、buffer 所有权和完成通知路径。
- 证明 997 返回时操作是“尚未完成但已提交”、还是“当前调用没有取得有效数据”，不能只依据数字本身推断。
- 在得到完成通知以前，禁止释放、复用或重复提交仍由异步操作占用的 buffer。
- 在确认来源以前，不在协议层或通用网络错误层全局把 997 映射为 `WouldBlock`、`TimedOut` 或连接断开。

### 1.3 Socket I/O 正确性的目标

独立实验必须明确区分以下状态：

```text
Progress(n)
RetryableNoProgress
PendingCompletion
ConnectionClosed
Fatal
```

要求：

- 同步 socket 的超时或暂时无进展只影响本次调用，不自动代表 TCP 失效。
- 非阻塞 socket 返回 `WouldBlock` 后必须等待 readiness，不能固定频率忙等。
- 异步 future 被取消或超时后，必须保留未完成操作的逻辑状态和写入偏移。
- 写操作必须支持部分写，继续写当前帧未发送的后缀。
- 当前帧不可中断；控制帧只能参加下一次完整帧选择，不能插入当前帧内部。
- 原始平台错误、Rust `ErrorKind`、I/O 模型和业务请求信息必须能在 trace/debug 中关联。

### 1.4 network-core 的目标运行时结构

`network-core` 最终应形成以下边界：

```text
socket owner / readiness loop
    |
    +-- inbound framer
    |       +-- control response / notice lane
    |       +-- data response lane
    |
    +-- resumable physical writer
            heartbeat > urgent > normal
            one complete frame at a time
```

- socket owner 负责读写、帧边界和传输错误分类，不执行磁盘 I/O、业务 handler 或不可控 callback。
- reader 在 writer 因背压暂时不可写时仍能读取入站控制回应。
- writer 只有一个物理 owner；多个业务线程只能向队列提交帧，不能直接并发写 socket。
- `heartbeat`、`urgent control` 和 `normal data` 保持现有优先级以及当前帧不可中断语义。
- `auth_start -> auth_finish`、`session_open` 等协议互斥语义由唯一 lifecycle owner 维护，不能因并行化而乱序。
- 数据请求可以并行等待和处理，但响应仍通过 request ID 独立匹配，业务处理不能占住 socket 读循环。

### 1.5 完成判定

本 TODO 完成必须同时满足：

- 用户机 997 已有确定的调用来源和处理契约。
- Windows/Linux 同步、非阻塞、readiness、异步/overlapped 语义都有实验或官方/源码证据。
- Linux `EAGAIN/EWOULDBLOCK`、Windows `TimedOut/WSAEWOULDBLOCK` 不会在写路径被误判为立即断链。
- 当前帧发生部分写或暂时无进展时，帧状态可恢复，未发送后缀不会丢失或从头重复发送。
- 当前数据帧写入受阻期间，network-core 仍能读取并分发 heartbeat response。
- 控制 handler、数据 handler、notice handler 和物理 writer 的阻塞边界有测试保护。
- auth/open/close 的互斥语义、request/response 配对、frame 完整性和协议格式不改变。
- 生产代码、实验说明、调试字段和联调文档描述的是同一套当前实现。

## 2. 当前现状

### 2.1 用户机 997 现场

用户机实际日志位于桌面 `C:\Users\Zightch\Desktop\yumedisk-log`，在 `tauri-client` 长时间读写和资源管理器缩略图访问场景中观察到 997，并伴随看门狗超时和掉盘现象。

当前已知事实和未决问题：

- 997 的数值符合 Windows `ERROR_IO_PENDING` / `WSA_IO_PENDING` 的典型值，但仅凭数值不能确定具体 API 来源。
- 当前 `network-core` 的生产 socket 路径使用同步 `std::net::TcpStream`，TLS 路径使用 `rustls::StreamOwned<TcpStream>`，没有显式 `WSARecv/WSASend`、OVERLAPPED 或 IOCP 完成队列。
- 因此，997 如果出现在 `network-core` 日志中，必须进一步确认是否来自其他 Windows I/O 层、驱动层、封装层或异步组件，不能默认认为是同步 `TcpStream::read/write` 的公共语义。
- 997 若来自 overlapped 操作，返回本身表示操作已经提交并等待完成，不表示“本次读取无效”或“可以直接跳过并释放 buffer”。
- 在来源和完成模型确认以前，不能通过全局错误映射掩盖 997。

### 2.2 Socket I/O lab

独立项目位于 [tools/io-pending-lab](../../tools/io-pending-lab/)：

- 使用 Rust `std::net::TcpStream` 测试同步阻塞、同步 timeout 和 nonblocking。
- 使用 Tokio `TcpStream` 测试 readiness-based async 行为。
- peer 在同一进程内创建，测试对象是 TCP loopback socket；没有文件、磁盘、SCSI、KMDF 或文件驱动 I/O。
- 通过延迟 peer 读取、分片发送、延迟 accept、收紧 socket buffer 构造可重复的读写窗口。
- 当前 lab 不测试 UDP，也不等同于真实公网丢包、乱序或 MTU 环境；它用于验证 API 语义、错误映射、部分写和背压。

已得到的主要结果：

| 场景 | Windows 本机 | Linux `linux_server-root` |
| --- | --- | --- |
| 同步 timeout 读 | `TimedOut / raw=10060` | `WouldBlock / raw=11`，对应 `EAGAIN/EWOULDBLOCK` |
| nonblocking 读 | `WouldBlock / raw=10035` | `WouldBlock / raw=11` |
| Tokio 读 | `try_read` 可见 `WouldBlock`；future timeout 后仍可继续收齐 | 同样可继续收齐 |
| 小窗口同步写 | Windows loopback 约 3-5ms 接受 16MiB，未形成真实阻塞 | 3秒实验截止时写出约224549字节，持续 `WouldBlock/raw=11` |
| 小窗口 Tokio 写 | 本机 loopback 约3-5ms完成 | 3秒 harness deadline 时写出约221413字节 |

实验结论：

- 读侧不能只判断 `ErrorKind::TimedOut`；Linux socket timeout 可能映射为 `WouldBlock`。
- 写侧也会发生部分写和长期背压；必须保留 offset，不能把一次 `write` 当成完整帧发送。
- Windows loopback 的大写入容易被本机 TCP 栈快速吸收，不能据此推断 WAN 写入不会挂起。
- `WouldBlock` 是“当前没有进展”，997 是“异步操作可能已提交但尚未完成”，两者不是同一状态。

### 2.3 当前 network-core 传输实现

当前实现位于 [transport_client.rs](../../windows/network-core/src/transport_client.rs) 和 [gateway_connection.rs](../../windows/network-core/src/gateway_connection.rs)。

现有正确部分：

- `WriterQueues` 已有 `heartbeat`、`urgent`、`normal` 三个队列。
- 取帧顺序为 `heartbeat > urgent > normal`。
- `write_frame_with_progress` 通过回调记录已写字节，当前帧完成前不会选择下一帧，符合 frame 不可中断条件。
- `GatewayConnection` 的接收循环、notice worker 和普通 response 分发已经有一定分流，普通 response 主要完成 pending request 配对，不直接执行磁盘业务。
- request ID、auth/open lifecycle 和 heartbeat 状态已经有独立状态记录，适合作为后续单一状态来源。

当前风险：

- `configure_stream_for_transport` 设置约10ms读超时、5s写超时，平台实际返回的 `ErrorKind` 不一致。
- `spawn_io_loop` 先完整执行 `write_frame_with_progress`，再调用 `stream.read`。当前帧写调用阻塞时，socket 读路径也停止。
- `write_all_with_progress` 隐藏了可恢复写状态。发生部分写后，如果后续写返回 `WouldBlock` 或 `TimedOut`，当前帧没有独立 offset 状态可恢复。
- `map_io_error_for_write` 当前只把 reset、broken pipe 等映射为连接关闭；`WouldBlock` 和 `TimedOut` 会作为普通 I/O 错误返回，最终可能关闭连接。
- reader 已经忽略读侧 `WouldBlock`/`TimedOut`，但这只是“继续循环”，不是 readiness 等待；在某些模型下可能形成短周期轮询。
- `send_urgent_control` 只保证进入高优先级队列，不保证正在阻塞的物理写立即让出 socket。
- heartbeat 请求超时后会进入连接关闭路径；在 writer 被背压、reader 又被 writer 阻塞的情况下，可能把处理饥饿误判成连接失效。
- TLS 使用 `StreamOwned`，不能在没有重新设计 TLS 状态归属的情况下简单复制 socket 并启动两个独立 writer/reader。

### 2.4 当前上层调用关系

- `DiskSession::read_at/write_at` 通过 `send_request_and_wait` 等待 response，但等待发生在调用方线程，不应占用 transport reader。
- heartbeat 在独立线程发送 urgent request 并等待 response。
- auth/open/describe 使用 urgent control，但仍必须遵守 lifecycle 互斥语义。
- notice 已有独立 notice worker，但 notice 队列满、handler 长时间阻塞和断线收束仍需要明确的容量、取消和 debug 证据。
- 数据异步流水线属于上层数据面；network-core 负责 transport readiness、frame 状态、响应分发和 pending request，不应把磁盘处理塞回 socket owner。

### 2.5 Windows 外置 API 诊断现状

为避免再次通过修改 `tauri-client` / `network-core` 热路径改变 997 的出现时序，当前已经撤回应用内自动诊断，改为独立的 [Windows API 外置诊断工具](../../tools/windows-api-diagnostic/README.md)：

- 启动器以挂起状态创建目标进程，注入 DLL，并等待 hook 就绪事件；注入或 hook 失败时不允许目标程序继续运行。
- DLL 使用 IAT hook 观测目标主程序和同目录应用 DLL，不修改 `rust-cli`、`tauri-client` 或 `network-core` 代码。
- 已覆盖同步 Winsock、overlapped Winsock、完成 API、Win32 文件/设备 API、NT 文件/设备 API、错误获取以及正常退出前日志收束。
- 真实 997 会记录 API 返回点的用户态调用栈、socket/handle、`OVERLAPPED`、请求与完成字节数，并开启三秒后续窗口，继续记录应用层调用了哪些 I/O、错误获取、关闭和等待 API。
- `STATUS_PENDING=259` 与 Win32/Winsock 997 分开处理。NT pending 会关联等待对象和 `IO_STATUS_BLOCK`，但正常 pending 不单独触发高频事故日志。
- hook 热路径只做固定容量入队和必要状态记录，格式化、磁盘写入和 PDB 符号化由独立线程完成；DLL 固定到目标进程生命周期，避免动态卸载时工作线程落入已卸载代码。
- 已通过 TCP lab 验证 `WSARecv -> 997 -> WSAGetLastError -> WSAGetOverlappedResult`，并通过独立 NT 命名管道实验验证 `NtReadFile -> STATUS_PENDING -> WaitForSingleObject -> IO_STATUS_BLOCK`。

当前 Rust toolchain 源码也已核对：`std::net::TcpStream` 标量读写走同步 `recv` / `send`；vectored 读写虽然调用 `WSARecv` / `WSASend`，但 `OVERLAPPED` 为 null；标准文件打开走 `CreateFileW`，同步文件读写才走 `NtReadFile` / `NtWriteFile` 和 `IO_STATUS_BLOCK` 完成链。这意味着用户机若再次出现非空 `OVERLAPPED` 的 997，可以直接排除当前标准库同步 `TcpStream` 标量路径；若只出现 NT 259，则不能把它当成 Win32 997。

该工具只能提供用户态边界证据。通过未观测 `GetProcAddress` 调用的函数、直接 syscall、未 patch 的系统 DLL 内部调用和 KMDF/WDF 内核栈仍不在当前范围；若现场最终指向内核，必须升级到 ETW/WPR 或内核调试。

## 3. 工作内容

### 3.1 用户机 997 来源确认

- [x] 建立外置 DLL 诊断工具，确保不修改客户端生产 I/O 路径即可抓取 997 返回点、用户态栈和三秒后续应用调用。
- [x] 为外置工具补齐启动就绪握手、固定容量事件环、独立日志线程、退出前收束和原始错误恢复。
- [x] 在可控实验中验证 Winsock 997 生命周期和 NT `STATUS_PENDING` 完成链。
- [ ] 对用户机日志中的每一条 997 建立时间线：进程、线程、模块、I/O 操作、request ID、socket/handle、时间和后续完成事件。
- [ ] 确认调用 API 是 `WSARecv/WSASend`、普通 `recv/send`、`ReadFile/WriteFile`、KMDF/WDF 请求，还是其他封装。
- [ ] 确认调用是否带 OVERLAPPED，是否返回 `SOCKET_ERROR`/`ERROR_IO_PENDING`，完成通知来自 IOCP、事件、回调还是其他线程。
- [ ] 记录 997 返回后 buffer 是否仍被占用，以及完成前是否发生了重复提交或释放。
- [ ] 若来源是文件/驱动 I/O，单独建立对应 I/O 模型文档和测试，不把它归入 socket transport 错误分类。
- [ ] 若来源是 network-core，补充 Rust API、平台原始错误和 I/O 模式的现场日志，并证明调用链不是同步 socket 之外的路径。

### 3.2 socket io lab 收束

- [x] 建立独立 Rust 项目，不依赖 YumeDisk、磁盘镜像、SCSI 或 `network-core`。
- [x] 覆盖 Windows 本机同步阻塞、timeout、nonblocking、Tokio 读写场景。
- [x] 覆盖 Linux `linux_server-root` 同参数对照，并保留 Rust 版本、平台和参数。
- [x] 覆盖分片读取、延迟读取、延迟 accept、小接收窗口和部分写。
- [ ] 增加明确的 `Progress/RetryableNoProgress/PendingCompletion/Closed/Fatal` 结果字段。
- [x] 增加 Windows 原生 overlapped 对照实验，明确验证 997 的真正完成流程；该实验与 `std::net::TcpStream` 实验分开。
- [ ] 增加 readiness 事件驱动场景，验证等待 readiness 后不会 busy-spin。
- [ ] 保留每次实验的参数、Rust 版本、原始错误、字节偏移、完成时间和 peer 观察字节数。

### 3.3 跨平台错误和 I/O 模型处理

- [ ] 在 transport 层定义内部 I/O 状态分类，不在协议层直接判断 raw error。
- [ ] 同步 timeout 模型下：Windows `TimedOut/10060` 和 Linux `WouldBlock/11` 统一归入“可重试、无进展”，但保留平台原始信息。
- [ ] nonblocking 模型下：Windows `WSAEWOULDBLOCK/10035`、Linux `EAGAIN/EWOULDBLOCK` 统一归入“等待 readiness”，禁止 sleep 自旋。
- [ ] overlapped/IOCP 模型下：997 只归入“已提交、等待完成”，不能当作无数据、超时或可重复提交。
- [ ] 对 `read=0`、`WriteZero`、reset、broken pipe、协议错误、取消和 deadline 到期分别定义状态转换。
- [ ] Windows 依据微软 `recv`、`send`、Winsock error codes、`WSAGetLastError`、overlapped I/O 文档核对行为。
- [ ] Linux 依据 `recv(2)`、`send(2)`、`socket(7)`、`epoll(7)`、Rust 标准库源码和 Mio/Tokio 实现核对行为。
- [ ] 社区资料只作为假设和交叉证据，必须能被平台源码、官方文档或本地实验复现后才能影响生产代码。

### 3.4 network-core 最小修复

- [ ] 把当前 `write_all` 路径改为可恢复的 `FrameWriteState`：帧头、payload、offset、完成状态和 TLS flush 状态唯一归属 transport writer。
- [ ] 发生部分写或 retryable no-progress 时保留当前帧，不丢弃、不从头重发、不选择下一帧。
- [ ] 将 socket owner 改成 readiness 驱动的读写循环，当前帧等待可写时仍处理可读事件。
- [ ] 保持一个物理 writer owner；heartbeat/urgent 只能在当前完整帧结束后参与下一帧选择。
- [ ] 将 transport reader、frame decoder、control response 分发和 data response 分发保持为清晰边界，禁止业务 handler 占住 socket owner。
- [ ] 为 TLS 路径明确 `StreamOwned` 的状态所有权，禁止简单复制 TLS stream 造成重复状态或并发写。
- [ ] 将 socket timeout 逐步收束为 transport 软件 deadline；所有 platform no-progress 由统一状态分类处理。
- [ ] heartbeat timeout 必须能区分“未入队”“排队过久”“当前帧发送中”“socket 无法写”“回应已读但业务未派发”和“连接已关闭”。
- [ ] 控制请求等待超时时遵守 auth/open/close 的协议语义，不能通过盲目重发造成重复认证、重复 open 或 lifecycle 乱序。
- [ ] drop-debug 和 trace 必须记录：当前帧优先级、payload 长度、offset、各队列深度、最老等待时间、最后一次读写错误、错误原始码、readiness 状态和 pending request。

### 3.5 测试和验收

- [ ] Windows：`10060` 读超时可继续，`10035` nonblocking 读可继续，部分写可续传。
- [ ] Linux：`EAGAIN/EWOULDBLOCK` 读写可继续，不能误断链，部分写可续传。
- [ ] 传输中一个数据帧未完成时，urgent frame 不进入物理写，但 heartbeat response 仍能被读取。
- [ ] heartbeat、auth/open、close notice 和普通 data response 在并发条件下 request ID 不错配。
- [ ] 阻塞 data handler、阻塞 notice handler、慢 normal writer 不影响 socket reader 和 control lane。
- [ ] writer retry、connection close、cancel、TLS error 和 peer EOF 都能唤醒所有等待方并收束 worker。
- [x] 997 overlapped 实验验证“提交 -> pending -> completion -> buffer release”的完整生命周期。
- [ ] 完成 `cargo test`、必要的并发/时序测试、Windows/Linux lab 回归、`cargo fmt --check` 和 `git diff --check`。

## 4. 开发原则约束

本节遵循 [docs/development/development-principles.md](../development/development-principles.md)，并补充当前网络链路的具体约束。

### 4.1 极简核心与激进更新

- 先修复当前同步 socket 的真实错误路径，不因为看到 997 就立即引入 Tokio、IOCP、多个 runtime 或多套 transport。
- readiness 状态机成立后，删除被替代的阻塞 `write_all` 串行路径，不长期保留同步/异步双轨。
- 不为尚未确认的文件驱动 997 在 network-core 中增加兼容分支。
- 新增抽象必须解决已验证的状态问题，不能用包装层掩盖 `write_all` 无法恢复的旧结构。

### 4.2 单一真实来源与边界闸口

- 当前帧 offset、TLS flush 状态、队列优先级和连接关闭状态各自只有一个 owner。
- transport 是平台错误分类和 frame 状态的唯一闸口；协议层只接收稳定的 transport 结果。
- lifecycle state 是 auth/open/close 互斥语义的唯一来源；业务 worker 不复制并修改 lifecycle 状态。
- request ID pending map 是 response 配对的唯一来源，不在数据 worker、handler 和 transport 中各自维护一份。
- 997 的最终分类必须绑定调用模型，不能只按 raw number 全局转换。

### 4.3 帧完整性和控制优先级

- 一个 frame 的长度头和 payload 必须连续完整发送。
- urgent 不能打断当前 frame，只能影响下一帧选择。
- 控制 lane 的优先级不能破坏 auth/open、close barrier、request/response 配对和必要的 session 顺序。
- 读取和写入可以并行推进，但同一个 socket 仍只有一个物理写 owner。
- 不以“直接跳过当前 write”代替恢复；必须保留未发送后缀或明确进入连接关闭状态。

### 4.4 层次依赖、复用和 TLS

- `network-core` 只负责 transport、协议 frame、request lifecycle 和 response 分发，不承载磁盘业务。
- 优先复用现有协议 parser、frame decoder、trace/drop-debug 和 connection lifecycle；不重新实现同一协议或做长期薄桥接。
- TLS 不是普通 `TcpStream` 的简单复制品；任何并发读写设计必须先明确 rustls connection state 的唯一 owner。
- 如果最终采用 Tokio/IOCP，必须整体定义 async transport contract，不能把同步 `StreamOwned` 外面包一个异步壳。

### 4.5 锁、取消和关闭

- 锁内只做状态更新、队列操作或所有权转移；禁止锁内执行 socket I/O、文件/磁盘 I/O、业务 handler 或外部 callback。
- retryable no-progress 不能触发连接关闭；fatal、EOF、reset 和明确 deadline policy 才能进入关闭路径。
- 取消 future 不等于底层 overlapped 操作已经取消；完成前不得复用相关 buffer。
- connection close 必须唤醒 writer、reader、pending request、control waiter、data worker 和 notice worker。

### 4.6 测试和文档跟随实现

- 每个新状态都要有可控 I/O、barrier 和事件记录，不能只用随机 sleep 证明时序。
- 测试必须覆盖 Windows/Linux 的真实错误映射、部分读写、队列满、控制优先级、TLS、关闭和取消。
- 生产代码、socket lab、drop-debug、trace 和文档中的字段名称及状态语义必须保持一致。
- 构建产物必须记录提交 ID、平台、配置、版本、大小和哈希，联调禁止使用旧产物。
- 文档完成后只保留当前真实口径；历史结论如果被实验推翻，应直接修正或归档，不保留互相矛盾的处理规则。

## 5. 其他内容

### 5.1 参考资料

Windows 官方资料：

- [`recv`](https://learn.microsoft.com/en-us/windows/win32/api/winsock2/nf-winsock2-recv)
- [`send`](https://learn.microsoft.com/en-us/windows/win32/api/winsock2/nf-winsock2-send)
- [Windows Sockets error codes](https://learn.microsoft.com/en-us/windows/win32/winsock/windows-sockets-error-codes-2)
- [`WSAGetLastError`](https://learn.microsoft.com/en-us/windows/win32/api/winsock/nf-wsagetlasterror)
- [Overlapped I/O](https://learn.microsoft.com/en-us/windows/win32/fileio/overlapped-i-o-2)

Linux、Rust 和 readiness 资料：

- [`recv(2)`](https://man7.org/linux/man-pages/man2/recv.2.html)
- [`send(2)`](https://man7.org/linux/man-pages/man2/send.2.html)
- [`socket(7)`](https://man7.org/linux/man-pages/man7/socket.7.html)
- [`epoll(7)`](https://man7.org/linux/man-pages/man7/epoll.7.html)
- Rust [`TcpStream`](https://doc.rust-lang.org/std/net/struct.TcpStream.html)、[`Read`](https://doc.rust-lang.org/std/io/trait.Read.html)、[`Write`](https://doc.rust-lang.org/std/io/trait.Write.html) 和 [`ErrorKind`](https://doc.rust-lang.org/std/io/enum.ErrorKind.html)
- Rust `std` 网络实现：[library/std/src/sys/net](https://github.com/rust-lang/rust/tree/master/library/std/src/sys/net)
- Tokio [`TcpStream`](https://docs.rs/tokio/latest/tokio/net/struct.TcpStream.html) 和 Mio [`TcpStream`](https://docs.rs/mio/latest/mio/net/struct.TcpStream.html)
- 社区资料：[Tokio issue tracker](https://github.com/tokio-rs/tokio/issues)、[Rust Users forum](https://users.rust-lang.org/)。社区内容只作为假设，必须回到源码、官方文档或实验验证。

### 5.2 联调和日志约束

- 用户机现场日志继续使用桌面 `yumedisk-log`，不把用户日志直接当成生产代码事实，必须关联版本、启动参数和构建哈希。
- Rust 客户端 trace/drop-debug、server debug 和用户机 997 日志需要用统一时间基线或记录采集时间，避免只按文件修改时间拼接因果。
- Linux 对照节点使用 `linux_server-root`，实验项目放在 `/work/io-pending-lab`；隔离 Rust 工具链放在 `/work/io-pending-rustup` 和 `/work/io-pending-cargo`。
- socket lab 使用 TCP loopback；真实公网链路、TCP/UDP 映射和 YumeDisk 联调另按联调文档执行，不把 lab 结果描述为真实公网吞吐结论。

### 5.3 本轮明确不做的事情

- 不把 997 全局替换为 `WouldBlock`。
- 不在没有完成模型证据时直接复用或释放 overlapped buffer。
- 不通过降低 heartbeat timeout、关闭 watchdog 或放宽掉盘判断掩盖传输饥饿。
- 不在 transport 层执行文件、磁盘、SCSI 或业务 handler。
- 不在当前 TODO 中复制协议、重写 whole 专用网络栈或新增长期兼容桥。
