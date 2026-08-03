# 联调环境说明

本文档整理当前多机联调环境的机器信息、机器角色、MCP 工具、文件传输方式、抓包口径和操作约束，作为跨主机验证与故障调试的统一参考。

更新时间：2026-07-21

## 1. 机器信息

### 1.1 基础信息表

| 机器 | MCP 名称 | 主机名 | 系统 | PowerShell | IPv4 | 关键盘符 |
| --- | --- | --- | --- | --- | --- | --- |
| 本机 | `localhost` | `LAPTOP-ZIGHTCH` | `Microsoft Windows 11 专业工作站版` `10.0.26200` | `7.6.2` | `192.168.86.1`, `192.168.23.1` | `C:`, `D:`, `Z:` |
| Win10 虚拟机 | `vm_win10` | `DESKTOP-7681BD7` | `Microsoft Windows 10 专业工作站版` `10.0.19045` | `7.6.2` | `192.168.86.129` | `C:`, `Z:` |
| Win11 虚拟机 | `vm_win11` | `TEST` | `Microsoft Windows 11 专业工作站版` `10.0.26100` | `7.6.2` | `192.168.86.128` | `C:`, `Y:` |

### 1.2 目录与网络补充

- 本机仓库工作目录：`C:\Users\Zightch\Desktop\driver`
- `vm_win10` 当前默认目录：`C:\Users\0\Desktop`
- `vm_win11` 当前默认目录：`C:\Users\0\Desktop`
- 本机联调相关网卡：
  - `VMnet1`: `192.168.86.1/24`
  - `VMnet0`: `192.168.23.1/24`
- 本机另有其他地址，例如 `172.23.80.1`、`192.168.2.141`，但当前联调主要只依赖 `VMnet1`

## 2. 机器角色

### 2.1 固定角色

- 本机：
  - 主开发机
  - 代码与文档修改入口
  - 默认构建机
  - 主机侧抓包机
  - HTTP 分发入口
- `vm_win10`：
  - Win10 行为验证机
  - 可承载 `gateway`、`storer`、`rust-cli`、驱动或原生测试程序
  - 适合做 Win10 对照实验
- `vm_win11`：
  - Win11 行为验证机
  - 可承载 `gateway`、`storer`、`rust-cli`、驱动或原生测试程序
  - 适合做 Win11 对照实验

### 2.2 角色分配建议

- 默认把“构建、改代码、抓包、统一分发”固定在本机。
- 虚拟机的服务角色按测试目标分配，不要把某个服务永久绑定到某一台 VM。
- 如果要做 Win10 / Win11 差异对比，尽量让两台 VM 跑同一类验证，只改变系统版本，不要同时混入不同测试目标。
- 如果要观察跨机链路，优先把通信双方分散到不同机器，不要优先依赖本机自连链路。

## 3. MCP 工具

### 3.1 当前可用目标

| 目标 | 权限级别 | 说明 |
| --- | --- | --- |
| `localhost` | 普通权限 | 本机日常读写文件、执行 PowerShell |
| `localhost_admin` | 管理员权限 | 需要管理员权限的本机动作 |
| `vm_win10` | 普通权限 | Win10 虚拟机联调入口 |
| `vm_win10_admin` | 管理员权限 | Win10 虚拟机管理员动作 |
| `vm_win11` | 普通权限 | Win11 虚拟机联调入口 |
| `vm_win11_admin` | 管理员权限 | Win11 虚拟机管理员动作 |

### 3.2 共同能力

以上 MCP 目标当前都提供以下能力：

- `read_file`
- `edit_file`
- `execute_pwsh`
- `terminal_start`
- `terminal_read`
- `terminal_write`
- `terminal_status`
- `terminal_list`
- `terminal_close`

### 3.3 使用约定

- 非必需场景默认只使用非管理员 MCP。
- 一次性命令优先用 `execute_pwsh`。
- 需要长期运行程序、持续看日志、分步交互时使用 `terminal_*`。
- 如果一个验证场景会同时跑多个进程，建议一个进程对应一个终端会话。
- 联调结束后要主动关闭遗留终端，避免影响下一轮验证。
- 清理联调残留进程时，不要误杀承载 MCP 的常驻进程。
  - 当前已知需要保护的典型例子包括：
    - `runner.exe --port 8013`
    - `runner.exe --port 8014`
    - `runner.py`
  - 还要保护承载产物下发的 `python -m http.server`。
    - 本机当前典型例子：
      - `python.exe -m http.server 80 --bind 192.168.86.1`
    - `vm_win10`、`vm_win11` 如果也临时承担 HTTP 分发，同样不要把对应 `python.exe -m http.server ...` 当作普通测试残留进程清掉。
  - 如果这些进程被清掉，对应 MCP 会直接断开，后续无法继续通过该目标执行命令。
  - 清理进程时应优先按明确的测试程序名、目标命令行或终端会话 ID 精确回收，不要做宽泛的 `python.exe` / `runner.exe` 全量清杀。

### 3.4 交互终端与一次性命令的分工

以下程序或场景，默认应使用 `terminal_*`：

- `gateway`
- `storer`
- `rust-cli`
- 其他需要长期常驻的服务进程
- 其他自带内置命令行、交互输入或需要持续观察标准输出的程序

原因：

- 这类程序通常不会立即退出。
- 联调时经常需要持续看日志、等待异步输出、分步输入命令或在运行中注入动作。

以下程序或场景，默认适合使用 `execute_pwsh`：

- `mkfs`
- 其他一次性执行、执行完即可返回结果的命令行工具
- 只需要拿一次标准输出或退出码的短命令

原因：

- 这类命令通常是“执行一次 -> 返回结果 -> 退出”，不需要保留进程上下文。

## 4. 文件传输

### 4.1 主机 HTTP 分发

- 当前本机 HTTP 入口：`http://192.168.86.1/`
- 当前监听方式：`python -m http.server 80 --bind 192.168.86.1`
- 当前监听进程：
  - 进程名：`python.exe`
  - 进程路径：`C:\Users\Zightch\.conda\envs\zightch\python.exe`
- 2026-06-17 已确认：
  - `vm_win10` 访问 `http://192.168.86.1` 返回 `200`
  - `vm_win11` 访问 `http://192.168.86.1` 返回 `200`

适用场景：

- 从本机构建后向 VM 分发驱动、可执行文件、脚本和测试数据
- 在 VM 中快速查看本机目录内容
- 不共享仓库工作区时的统一下载入口

### 4.2 rclone 共享盘

#### 4.2.1 当前挂载

| 机器 | 盘符 | 卷标 | 文件系统 |
| --- | --- | --- | --- |
| 本机 | `Z:` | `1panel 001` | `FUSE-rclone` |
| `vm_win10` | `Z:` | `1panel 001` | `FUSE-rclone` |
| `vm_win11` | `Y:` | `my_s3 001` | `FUSE-rclone` |

#### 4.2.2 已知情况

- 你提供的信息是：该共享盘已经人工验证过可跨机器互通，一端写入、另一端可以读取。
- 共享盘表现上存在同步延迟，某一端写入后，另一端不一定会立刻看到变化，必要时要等待一小段时间并刷新目录视图。
- 共享盘不适合直接修改已有文件；直接改写时会提示无写权限。
- 共享盘更适合一次性写入新文件，例如手工粘贴一个完整文件。
- 2026-06-17 本轮 MCP 快速探测只确认到以下事实：
  - 本机与 `vm_win10` 都能看到 `Z:\joint-probe-host-20260617-074153.txt`
  - 该文件大小为 `0`，因为本轮通过 MCP 用 `Set-Content` 直接写入时返回了 `Access denied`
  - `vm_win11` 的 `Y:` 在本轮探测中没有看到这个同名探针文件；结合你的补充信息，更合理的解释是共享盘存在同步延迟或可见性刷新延迟
  - 本机、`vm_win10`、`vm_win11` 三端通过 MCP 直接向挂载盘根目录写文件时，本轮都返回了 `Access denied`

#### 4.2.3 当前结论

- 共享盘“存在挂载”这一点是确定的。
- 该共享盘已经有人工验证过的跨机互通能力，但跨机可见性可能不是实时的。
- 通过命令直接改写文件不是稳定路径，出现“无写权限”是已知现象。
- 更合适的使用方式是一次性写入完整新文件，而不是原地修改已有文件。
- 在没有补充出“已知可写目录”之前，不要把挂载盘根目录视为稳定写入路径。

#### 4.2.4 当前建议

- 产物分发的主路径仍然优先使用 `http://192.168.86.1/`。
- rclone 共享盘更适合作为补充通道，尤其适合一次性投放完整产物。
- 如果某端刚写入而另一端没立刻看到，先考虑同步延迟，等待后再刷新和复查。
- 不要把共享盘当作“可原地编辑”的工作目录使用。
- 等你确认共享盘上的实际可写目录后，应把该目录路径补进本文档。

## 5. 网络与抓包

### 5.1 当前联调网络入口

- 本机通过 `VMnet1` 暴露主机侧地址 `192.168.86.1/24`。
- `vm_win10` 当前地址：`192.168.86.129`
- `vm_win11` 当前地址：`192.168.86.128`
- 当前虚拟机访问本机产物和目录列表时，统一走 `http://192.168.86.1/`

### 5.2 `Npcap` 抓包口径

- 正式抓包方案统一使用 `Npcap`，命令行入口使用 Wireshark 自带的 `dumpcap.exe`。
- 抓包应在目标流量实际经过的机器上进行；当前主要用于观察 `gateway` 对外客户端端口 `9736` 的联调流量。
- 2026-07-21 已在 `vm_win11` 确认：
  - `Npcap 1.88` 已安装且服务正在运行。
  - `Wireshark 4.6.7` 已安装，`dumpcap.exe` 位于 `C:\Program Files\Wireshark\dumpcap.exe`。
  - `\Device\NPF_Loopback` 可用于抓取本机回环流量。

在 `vm_win11` 抓取本机 `9736/TCP` 回环流量的推荐命令：

```powershell
$captureDir = Join-Path ([Environment]::GetFolderPath('Desktop')) 'captures'
New-Item -ItemType Directory -Path $captureDir -Force | Out-Null

$dumpcap = 'C:\Program Files\Wireshark\dumpcap.exe'
& $dumpcap -D
& $dumpcap -i '\Device\NPF_Loopback' -f 'tcp port 9736' -s 0 -w (Join-Path $captureDir 'yume-9736.pcapng')
```

说明：

- `-D` 用于在每轮联调前确认当前接口列表。
- `-i '\Device\NPF_Loopback'` 明确选择 Npcap 回环接口，不依赖可能变化的数字序号。
- `-f 'tcp port 9736'` 只保留 `9736/TCP` 样本，避免抓取无关流量。
- `-s 0` 表示抓取完整包。
- 抓包应在交互终端中运行，验证结束后用 `Ctrl+C` 停止并等待文件正常收束。

### 5.3 当前抓包边界

- 同一台 Windows 机器上的本机自连链路统一使用 `\Device\NPF_Loopback` 抓取，包括域名解析到 `127.0.0.1` 的场景。
- 跨机器链路应先用 `dumpcap -D` 找到流量实际经过的实体网卡，再通过 `-i` 指定该接口。
- 如果一轮验证同时包含回环和跨机流量，应分别启动抓包会话并分别落盘，避免遗漏链路或混淆接口边界。
- `zydn` 明文链路可直接观察 `Hello` 及后续协议消息；`zydns` 链路只能直接观察 TCP、TLS 握手、密文记录、时序和断连行为，不能把加密后的 `Hello` 当作可直接解析的明文样本。

### 5.4 导出与清洗

`dumpcap` 直接生成 `pcapng`，不再需要先生成 `etl` 再转换。将抓包文件传回本机仓库后，可继续使用现有脚本清洗心跳包块：

```powershell
python C:\Users\Zightch\Desktop\driver\tools\clean_pcap_heartbeats.py --input C:\Users\Zightch\Desktop\driver\tmp\npcap-joint.pcapng --output C:\Users\Zightch\Desktop\driver\tmp\npcap-joint.clean.pcapng
```

导出产物约定：

- 抓包机：`Desktop\captures\yume-9736.pcapng`
- 传回本机后：`tmp/npcap-joint.pcapng`
- 清洗后：`tmp/npcap-joint.clean.pcapng`

### 5.5 当前观测重点

- `zydn` 的 `client -> gateway` 是否呈现 `TCP -> Hello -> AuthStart / AuthFinish / SessionOpen / SessionDescribe`
- `zydns` 的 `client -> gateway` 是否呈现 `TCP -> TLS`，握手完成后是否持续产生 TLS 应用数据记录
- 若 `storer` 部署在另一台机器上，再观察 `storer -> gateway` 是否呈现 `TCP -> Hello -> StorerRegister -> SessionOpen / SessionDescribe`
- `rust-cli` 挂载输出中的 `raw_limit_bytes=61440`
- `9736` 流量中的 `ReadAt / WriteAt` 次数、长度和顺序
- flush 前后 `ro` 侧看到新字节的时机
- 心跳包块清洗前后的协议重组结果

## 6. 推荐工作流

1. 在本机构建目标产物。
2. 优先通过 `http://192.168.86.1/` 向目标 VM 分发文件。
3. 如果要使用共享盘，先确认使用的是文档中约定的可写目录，而不是挂载盘根目录。
4. `gateway`、`storer`、`rust-cli` 等常驻或交互式程序用 `terminal_*` 运行；`mkfs` 这类一次性工具直接用 `execute_pwsh`。
5. 如果要抓包，在目标流量经过的机器上使用 `Npcap + dumpcap`；同机自连选择回环接口，跨机流量选择对应实体网卡。
6. 验证结束后关闭遗留终端，并回收临时抓包文件与调试产物。

## 7. 使用约束

- 虚拟机默认不共享本机仓库工作区。
- 本文档描述的是“环境事实”和“稳定入口”，不承接某一轮测试步骤或临时排障记录。
- 如果以下任一事实发生变化，应先更新本文档，再继续依赖本文档执行联调：
  - 主机 HTTP 地址、端口或绑定方式变化
  - VM 名称、IP、盘符映射变化
  - `Npcap` 或 Wireshark 安装状态、抓包接口名称发生变化
  - 共享盘可写目录发生变化
  - 共享盘同步延迟或写入限制的行为发生变化
