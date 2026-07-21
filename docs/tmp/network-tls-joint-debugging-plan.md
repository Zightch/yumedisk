# Client-Server TLS 重构联调方案

## 1. 目标要求

本文件只承接 2026-07-21 开始的 client-server TLS bootstrap 真实环境联调，执行与归档遵守 [工作流](../development/workflow.md) 和 [进度归档说明](../progress/README.md)。正式协议事实以 [Transport](../protocols/network/transport.md) 为准，本文件不反向定义协议。

本轮需要验证：

- `zydn` 固定执行 `TCP -> Hello`，`zydns` 固定执行 `TCP -> TLS -> Hello`。
- client TLS 只由规范化 `server_url` 的 scheme 决定，server listener TLS 只由 cert/key 是否成对配置决定。
- scheme 与 listener 模式不匹配时直接失败，不探测、不协商、不降级、不用明文重试。
- Hello 请求和成功响应 body 均为空，不再携带 `tls: true` 或其他 TLS capability。
- Rust client 的 TCP connect、TLS 握手和 Hello 分别具有独立 `5s` 超时；本轮重点实测 TLS 握手和 Hello 两个窗口。
- Go server 的 TLS 握手具有独立 `5s` 超时。
- 相同规范化 `server_url` 复用同一条 connection；不同 scheme 不复用。
- rust-cli 仍按规范化 `server_url` 完成远端盘判重，并能在最后一个 session 释放后移除、关闭和重新建立 TLS connection。
- `gateway` 和 `storer role=whole` 的 client-facing listener 均符合相同 bootstrap 口径。

本轮不覆盖：

- `gateway <-> storer` TLS、mTLS、注册和重连联调。
- tauri-client、浏览器 import、draft/restore/rescan UI 流程。
- 跨机器网络、吞吐、长稳、驱动盘符 I/O 和缓存性能。
- 证书自动签发、部署更新和生产私钥管理。

## 2. 当前环境

### 2.1 本轮特殊机器分工

通用机器角色继续以 [联调环境说明](../development/joint-debugging-environment.md) 为准。本轮是单独特例，不修改通用角色：

- 本机只负责修改代码、构建、计算产物哈希和通过 `http://192.168.86.1/` 分发。
- 所有被测进程都在 `vm_win11` 的交互终端运行，包括 server、rust-cli、超时测试桩和 `dumpcap`。
- 所有 client-server 流量都走 `vm_win11` 回环，不用本机或 VMnet1 承载被测链路。
- 不在 `vm_win10` 启动本轮进程。

### 2.2 已确认事实

| 项目 | 当前值 |
| --- | --- |
| VM | `vm_win11`，主机名 `TEST`，Windows 11 `10.0.26100` |
| VM 地址 | `192.168.86.128/24` |
| 测试域名 | `test.staticplant.top -> 127.0.0.1` |
| 可信证书 | `C:\Users\0\Desktop\test.staticplant.top\test.staticplant.top.pem` |
| 可信私钥 | `C:\Users\0\Desktop\test.staticplant.top\test.staticplant.top.key` |
| 证书 SAN | `test.staticplant.top`、`www.test.staticplant.top` |
| 证书有效期终点 | `2026-07-24 07:59:59` |
| 系统链校验 | `certutil -verify` 成功，`dwErrorStatus=0` |
| 抓包组件 | `Npcap 1.88`，服务正在运行 |
| 抓包命令 | `C:\Program Files\Wireshark\dumpcap.exe`，Wireshark `4.6.7` |
| 回环接口 | `\Device\NPF_Loopback` |

证书有效期是硬前置条件。每次开始或续跑联调前都重新校验证书；如果剩余有效期不足以覆盖本轮测试，先更换证书，不把证书过期误判成 TLS 实现缺陷。

### 2.3 隔离目录与端口

VM 上新建独立目录，不复用桌面已有的 `client-tls-test` 或 `storer-tls-joint` 运行目录：

```text
C:\Users\0\Desktop\network-tls-joint-20260721\
  bin\
  whole-plain\
  whole-tls\
  whole-untrusted\
  gateway-plain\
  gateway-tls\
  helpers\
  captures\
  logs\
```

固定端口：

| 端口 | 用途 |
| --- | --- |
| `9736` | 当前正在验证的 whole/gateway client-facing listener；各模式串行运行 |
| `9836` | gateway 的 storer-facing listener；本轮不连接 |
| `19736` | TCP 建立后不发送 TLS 数据的握手超时桩 |
| `19737` | 完成 TLS 后不回复 Hello 的超时桩 |

切换 case 前必须确认上一进程已经退出、端口已释放。清理只按本轮明确的可执行文件、PID 或 terminal session ID 进行，不宽泛终止 `python.exe`、`runner.exe` 或其他环境常驻进程。

### 2.4 产物与敏感信息

本机构建并分发：

```powershell
# C:\Users\Zightch\Desktop\driver\server
go build -o ..\out\tls-joint\gateway.exe .\cmd\gateway
go build -o ..\out\tls-joint\storer.exe .\cmd\storer

# C:\Users\Zightch\Desktop\driver\windows\rust-cli
cargo build --release --bin rust-cli --bin network-auth-open
```

需要分发的正式产物为 `gateway.exe`、`storer.exe`、`rust-cli.exe` 和 `network-auth-open.exe`。本机和 VM 分别计算 SHA-256，哈希一致后才开始测试。

约束：

- 可信证书私钥只使用 VM 桌面现有文件，不复制回仓库，不写入抓包或结果文档。
- claim code 和 gateway token 只保存在 VM 本轮隔离目录的配置中；归档日志时统一脱敏。
- 为“不受信任证书”用例生成的自签证书只属于本轮测试材料，不加入系统信任存储。
- 每个 server 配置使用绝对证书路径，避免工作目录变化导致测试对象发生偏移。
- whole 明文、可信 TLS 和不可信 TLS 配置使用同一份有效测试镜像的独立副本，并使用同组 rw/ro claim code，保证模式间只改变 listener TLS 配置。

### 2.5 测试桩

超时测试桩使用 `vm_win11` 自带的 PowerShell 7 和 .NET，不引入生产代码：

- `tcp-stall.ps1`：监听 `127.0.0.1:19736`，accept 后保持 TCP 打开至少 `10s`，不发送任何 TLS 字节。
- `tls-hello-stall.ps1`：监听 `127.0.0.1:19737`，通过 `X509Certificate2.CreateFromPemFile(cert, key)` 和 `SslStream` 完成 TLS server 握手，读取 client Hello 后保持连接至少 `10s`，不发送 HelloResponse。
- 两个脚本都只接受一条连接，输出 accept、TLS 完成、Hello 收到和关闭时间，然后退出。

开始测试前先单独验证 TLS 桩加载到的证书 `HasPrivateKey=True`，且 DNS name 为 `test.staticplant.top`。

## 3. 工作内容

### 3.1 执行总原则

1. 每个 case 使用独立 server/rust-cli/dumpcap 交互终端，先抓包，再启动 server 或测试桩，最后启动 client。
2. 每个 case 只改变表格中明确列出的变量；server 模式、URL scheme、host 和证书不能同时随意变化。
3. 预期失败必须同时满足“client 失败、server 行为符合预期、抓包没有降级/重试”才能判定通过。
4. 任一 case 暴露代码缺陷后立即保存现场并停止后续依赖 case；修复、单元测试、重新构建和重新分发后从该 case 重跑。
5. 时间窗口使用 Stopwatch 记录，不用人工目测。默认 `5s` 的联调验收区间为 `4.5s..7.0s`；超出后结合抓包和终端时间戳判断。
6. 每轮结束都先正常停止抓包和 server，再关闭对应 terminal session。

### 3.2 抓包口径

每个 case 单独落盘：

```powershell
$dumpcap = 'C:\Program Files\Wireshark\dumpcap.exe'
& $dumpcap -i '\Device\NPF_Loopback' -f 'tcp port <case-port>' -s 0 `
  -w 'C:\Users\0\Desktop\network-tls-joint-20260721\captures\<case-id>.pcapng'
```

抓包验收重点：

- 新 connection 数量以首次 SYN 和 `tcp.stream` 为准。
- TLS ClientHello、ServerHello、alert、FIN/RST 和时间间隔使用 `tshark` 复核。
- 明文 Hello 用魔数 `59:44:48:4c`（`YDHL`）定位，并核对 request/response 的 `body_len=0`。
- `zydns` 在 TLS 完成后的 Hello 属于加密应用数据，不要求从无密钥抓包中解析明文协议。
- “无降级”不能只看 client 错误文本，必须确认同一动作没有新建第二条明文重试 connection。

### 3.3 前置检查

执行 `E-01` 到 `E-06`：

| ID | 检查 | 通过条件 |
| --- | --- | --- |
| `E-01` | 核对本机与 VM 四个 exe 的 SHA-256 | 逐个一致 |
| `E-02` | `Resolve-DnsName test.staticplant.top` | 只用于本轮的目标 A 记录为 `127.0.0.1` |
| `E-03` | `certutil -verify` 可信 PEM | 链成功、SAN 正确、证书仍在有效期 |
| `E-04` | `dumpcap -D` 和 loopback 1 秒探针 | 存在 `NPF_Loopback`，空抓包退出码为 `0` |
| `E-05` | 查询 `9736/9836/19736/19737` | 无本轮外监听占用 |
| `E-06` | 启动 rust-cli，执行 `help` | `auth` 参数显示为 `<server_url>`，无 `require_tls` 输入 |

### 3.4 明文基线

启动 `storer role=whole` 明文配置：`whole.listen_addr=127.0.0.1:9736`，cert/key 均为空。

| ID | 操作 | 通过条件 |
| --- | --- | --- |
| `P-01` | `auth zydn://test.staticplant.top:9736 <rw-claim> target=20 cache=false` | mount 成功；输出规范化 `server_url`；抓包严格为 TCP 后明文 Hello，request/response body 均为空 |
| `P-02` | `network-auth-open.exe zydns://test.staticplant.top:9736 <placeholder>` | 失败；只出现一条 TLS ClientHello connection；没有随后发送明文 Hello 的重试 |
| `P-03` | rust-cli 输入裸地址 `127.0.0.1:9736` 和带 path 的 URL | 在 URL 边界立即拒绝，抓包没有 SYN |

`P-01` 完成后执行 `rm target=20`，确认 server 回到无 client session 状态，再进入下一组。

### 3.5 可信 TLS 主链

启动 `storer role=whole` 可信 TLS 配置，cert/key 指向 VM 桌面的 `test.staticplant.top.pem/.key`。

| ID | 操作 | 通过条件 |
| --- | --- | --- |
| `T-01` | `auth zydns://test.staticplant.top:9736 <rw-claim> target=21 cache=false` | 系统 CA 与域名校验通过，mount 成功；抓包为一条 `TCP -> TLS -> application data` 链路 |
| `T-02` | 保持 `T-01` 挂载，执行 `auth zydn://test.staticplant.top:9736 <ro-claim> target=22 cache=false` | 明文模式失败且新开独立 TCP stream；原 TLS 挂载仍在线；没有把现有 TLS connection 当作 `zydn` 复用 |
| `T-03` | `network-auth-open.exe zydns://127.0.0.1:9736 <placeholder>` | 证书 identity 校验失败；不因 DNS 以外的 IP endpoint 放宽校验；没有明文回退 |
| `T-04` | `network-auth-open.exe zydn://test.staticplant.top:9736 <placeholder>` | TLS listener 拒绝明文 Hello；只有一条 connection，没有再尝试 TLS 或其他模式 |

### 3.6 URL 规范化、复用与判重

继续使用可信 TLS whole 和同一个 rust-cli 进程：

| ID | 操作 | 通过条件 |
| --- | --- | --- |
| `R-01` | 先以 `zydns://TEST.STATICPLANT.TOP:9736` 挂载 rw，再以小写等价 URL 挂载 ro | 两次输出都落到同一规范化 URL；抓包只有一个 TCP stream 和一次 TLS 握手 |
| `R-02` | 第二次挂载进入 `SessionDescribe` 后做本地判重 | 因相同 `remote_backend_id` 返回 `duplicate remote backend`；临时 session 被关闭，第一块盘保持在线 |
| `R-03` | 对第一块盘执行 `rm target=<id>`，等待关闭后再次用同一 TLS URL 挂载 | 删除后旧 connection 出现 FIN/RST；再次挂载产生新的 TCP/TLS 握手并成功，证明池中旧项已移除 |

为避免 `T-02` 的失败状态干扰，`R-01` 到 `R-03` 使用新启动的 rust-cli 进程和独立抓包文件。

### 3.7 证书拒绝

在本机使用 OpenSSL 生成只用于本轮的短期自签证书，SAN 保持为 `test.staticplant.top`；将其作为测试材料分发到 VM，但不导入任何系统信任存储。启动 `whole-untrusted` 后执行：

| ID | 操作 | 通过条件 |
| --- | --- | --- |
| `C-01` | `network-auth-open.exe zydns://test.staticplant.top:9736 <placeholder>` | 因未知 CA 失败；server 收到 TLS alert/断连；没有明文重试 |

该 case 只验证“不受信任 CA 被拒绝”，不与 `T-03` 的 hostname mismatch 混为同一结论。

### 3.8 独立超时

| ID | 服务端 | 客户端操作 | 通过条件 |
| --- | --- | --- | --- |
| `X-01` | `tcp-stall.ps1`，端口 `19736` | Stopwatch 包围 `network-auth-open.exe zydns://test.staticplant.top:19736 <placeholder>` | TCP 已成功，TLS 握手约 `5s` 超时；exit code 非零；抓包无 Hello、无第二条降级连接 |
| `X-02` | `tls-hello-stall.ps1`，端口 `19737` | Stopwatch 包围 `network-auth-open.exe zydns://test.staticplant.top:19737 <placeholder>` | TLS 握手先成功，桩确认已收到 Hello；client 再等待约 `5s` 后独立 Hello 超时；无新连接 |
| `X-03` | 正常可信 TLS whole，端口 `9736` | PowerShell `TcpClient` 只建立 TCP 后保持静默并等待读取 EOF | Go server 在约 `5s` 后主动关闭 stalled TLS handshake；抓包时间差与 server 日志一致 |

计时记录至少包含：开始时间、TCP accept 时间、TLS 完成时间（适用时）、Hello 收到时间（适用时）、client 返回时间、总毫秒数和进程退出码。

### 3.9 Gateway listener 一致性

whole 完成全部主链后，使用 `gateway.exe` 串行执行两个最小 parity case。gateway 不需要有效 storer route，因为这里只验证 `connect + bootstrap`，不执行 auth/open：

| ID | Gateway client listener | 操作 | 通过条件 |
| --- | --- | --- | --- |
| `G-01` | cert/key 为空 | 交互运行 `network-auth-open.exe zydn://test.staticplant.top:9736 <placeholder>` | 输出 `state=ready(network-auth-open)`；输入 `exit` 后正常关闭 |
| `G-02` | 使用可信 cert/key | 交互运行 `network-auth-open.exe zydns://test.staticplant.top:9736 <placeholder>` | TLS 和 Hello 完成并进入 ready；输入 `exit` 后正常关闭 |

两个 case 都保存独立 pcapng，用于确认 gateway 与 whole 的 client-facing bootstrap 顺序一致。

### 3.10 结果记录与完成条件

每个 case 在 VM 的 `logs\results.md` 记录：

```text
case_id:
binary_sha256:
server_mode:
server_config: plain | trusted-tls | untrusted-tls | stall
server_url:
started_at:
finished_at:
elapsed_ms:
client_exit_code:
expected:
actual:
pcapng:
packet_summary:
result: PASS | FAIL | BLOCKED
notes:
```

不得记录完整 claim code、gateway token 或私钥内容。

本轮完成必须同时满足：

- `E/P/T/R/C/X/G` 全部 case 有明确结果，核心 case 不存在 `BLOCKED`。
- 所有成功链路均符合固定 bootstrap 顺序。
- 所有失败链路均没有探测、协商、降级或明文重试。
- TLS 握手和 Hello 的独立超时均有 Stopwatch 与抓包双重证据。
- URL 规范化复用、scheme 隔离、重复拒绝和 connection 释放重建均有 rust-cli 输出与 connection 数量证据。
- 终端、监听端口和测试桩全部清理；可信私钥未离开 VM 原目录；自签测试材料未进入信任存储。

联调通过后，完成事实和验收摘要归档到当天的 `docs/progress/YYYY-MM-DD.md`。原始 pcap、未脱敏日志、二进制和本地配置不提交 Git；若发现代码缺陷，则另起当前待办，只记录尚未完成的修复与复测工作。

## 4. 开发原则约束

- 遵守“极简核心”：whole 承担完整 auth/session 主链，gateway 只补 listener parity，不扩成 gateway-storer 全链测试。
- 遵守“单一真实来源”：client 只改变 `server_url`，不另设 TLS bool；server 只改变 cert/key 配置，不引入 `require_tls`。
- 遵守“边界闸口”：裸地址、非法 URL、hostname mismatch 和未知 CA 都必须在各自唯一边界失败。
- 遵守“激进更新”和“删除优先”：不测试旧 `server_addr + require_tls`、Hello capability 或 TLS upgrade 兼容路径，也不为它们构造测试桥。
- 遵守“测试覆盖”：同时保留成功、错配、证书、超时、复用、判重、释放和两个 listener 宿主的证据。
- 遵守“文档跟随实现”：本文件只记录本轮未完成联调方案；完成事实进入进度归档，正式协议仍只由正式文档定义。
- 遵守单步停止：完成一个可以独立验收的联调子步骤后，保存证据、归档、提交并停止，等待确认后再继续下一步。
