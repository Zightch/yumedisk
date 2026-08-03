# 联调环境说明

本文档整理当前多机联调环境的机器信息、机器角色、MCP 工具、文件传输方式、抓包口径和操作约束，作为跨主机验证与故障调试的统一参考。

更新时间：2026-08-03

## 1. 机器信息

### 1.1 基础信息表

| 机器 | MCP 名称 | 主机名 | 系统 | shell | IPv4 | 关键盘符 |
| --- | --- | --- | --- | --- | --- | --- |
| 本机 | `localhost` | `LAPTOP-ZIGHTCH` | `Microsoft Windows 11 专业工作站版` `10.0.26200` | `pwsh` | `192.168.86.1`, `192.168.23.1` | `C:`, `D:`, `Z:` |
| Win10 虚拟机 | `vm_win10` | `DESKTOP-7681BD7` | `Microsoft Windows 10 专业工作站版` `10.0.19045` | `pwsh` | `192.168.86.129` | `C:`, `Z:` |
| Win11 虚拟机 | `vm_win11` | `TEST` | `Microsoft Windows 11 专业工作站版` `10.0.26100` | `pwsh` | `192.168.86.128` | `C:`, `Y:` |
| 公网 Linux 服务端主机 | `linux_server-root` | Linux 服务端环境 | Linux 环境 | `bash` | 无, 通过mcp访问 | `/work` |

### 1.2 目录与网络补充

- 本机仓库工作目录：`C:\Users\Zightch\Desktop\driver`
- `vm_win10` 当前默认目录：`C:\Users\0\Desktop`
- `vm_win11` 当前默认目录：`C:\Users\0\Desktop`
- 本机联调相关网卡：
  - `VMnet1`: `192.168.86.1/24`
  - `VMnet0`: `192.168.23.1/24`
- 本机另有其他地址，例如 `172.23.80.1`、`192.168.2.141`，但当前联调主要只依赖 `VMnet1`
- `linux_server-root` 是远端服务端联调节点，通过 runner_bash 提供 Linux shell 与交互式终端能力
- 远端节点的 `/work` 是服务运行工作目录，不等同于本项目源代码目录；项目源代码和构建产物通过远端 HTTP 分发入口访问
- Linux 服务端对外映射端口为 `sxjc1.staticplant.top:10710-10719`，TCP 和 UDP 均可用
  - `10710` 固定保留给 `linux_server-root` MCP，不用于业务服务
  - `10711-10719` 用于 YumeDisk server、网关、实验服务和其他联调任务；启动任务时必须明确记录实际选用的端口
  - 本机、`vm_win10`、`vm_win11` 均可访问这些公网映射端口
- 远端 runner_bash 自身目录不作为项目工作区使用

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
- `linux_server-root`：
  - 远端 Linux 服务端联调节点
  - 可承载 `gateway`、`storer`、`whole` 及其他需要长期运行的服务端程序
  - 适合观察跨公网链路、服务端日志和远端运行状态
  - 通过 runner_bash 的交互式终端管理常驻进程，不把服务端工作目录当作本项目修改入口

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
| `linux_server-root` | 远端 root 权限 | Linux 服务端联调入口 |

### 3.2 共同能力

以上 MCP 目标当前都提供以下文件和终端能力：

- `read_file`
- `edit_file`
- `terminal_start`
- `terminal_read`
- `terminal_write`
- `terminal_status`
- `terminal_list`
- `terminal_close`

一次性命令入口按运行环境区分：

- Windows 目标使用 `execute_pwsh`
- Linux 目标使用 `execute_bash`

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
      - `python.exe -m http.server 11000 --bind 192.168.86.1`
    - `vm_win10`、`vm_win11` 如果也临时承担 HTTP 分发，同样不要把对应 `python.exe -m http.server ...` 当作普通测试残留进程清掉。
  - 如果这些进程被清掉，对应 MCP 会直接断开，后续无法继续通过该目标执行命令。
  - 清理进程时应优先按明确的测试程序名、目标命令行或终端会话 ID 精确回收，不要做宽泛的 `python.exe` / `runner.exe` 全量清杀。

### 3.4 交互终端与一次性命令的分工

以下程序或场景，默认应使用 `terminal_*`：

- `gateway`
- `storer`
- `whole`
- `rust-cli`
- 其他需要长期常驻的服务进程
- 其他自带内置命令行、交互输入或需要持续观察标准输出的程序

在 `linux_server-root` 上，`gateway`、`storer`、`whole` 等常驻任务必须使用交互式终端启动和管理，以便持续读取日志、发送终止信号和确定性收束进程。`execute_bash` 只用于一次性探查、准备和收集信息，不用于承载需要长期运行的服务。

原因：

- 这类程序通常不会立即退出。
- 联调时经常需要持续看日志、等待异步输出、分步输入命令或在运行中注入动作。

以下程序或场景，默认适合使用一次性命令入口：

- `mkfs`
- 创建大文件时，Linux 优先使用 `fallocate -l <size> <path>`，Windows 优先使用 `fsutil file createnew <path> <size-in-bytes>`，只快速分配目标大小即可；不要使用 `dd` 等需要逐块填充整个文件的工具，以免无谓消耗联调时间。
- 其他一次性执行、执行完即可返回结果的命令行工具
- 只需要拿一次标准输出或退出码的短命令

Windows 使用 `execute_pwsh`，远端 Linux 使用 `execute_bash`。

原因：

- 这类命令通常是“执行一次 -> 返回结果 -> 退出”，不需要保留进程上下文。

## 4. 文件传输

### 4.1 本机 HTTP 分发

- 当前本机 HTTP 入口：`http://192.168.86.1:11000/`
- 当前监听方式：`python -m http.server 11000 --bind 192.168.86.1`
- 当前监听进程：
  - 进程名：`python.exe`
  - 进程路径：`C:\Users\Zightch\.conda\envs\zightch\python.exe`
- 2026-06-17 已确认：
  - `vm_win10` 访问 `http://192.168.86.1:11000/` 返回 `200`
  - `vm_win11` 访问 `http://192.168.86.1:11000/` 返回 `200`

适用场景：

- 从本机构建后向 VM 分发驱动、可执行文件、脚本和测试数据
- 在 VM 中快速查看本机目录内容
- 不共享仓库工作区时的统一下载入口

### 4.2 远端项目 HTTP 分发

- 远端项目 HTTP 入口：`http://sxjc1.staticplant.top:11000/`
- 该入口用于访问本项目目录、构建产物和联调材料
- `vm_win10`、`vm_win11` 与本机处于同一联调网段时，优先使用本机内网入口，避免绕行公网
- `linux_server-root` 获取项目文件或服务端产物时使用远端 HTTP 入口，再将需要运行的文件放入 `/work` 等服务运行目录
- 远端 `/work` 只表示服务端运行工作目录，不应据此推断它就是 HTTP 分发的项目根目录

### 4.2.1 构建产物正确性

联调前必须确认目标机器运行的是本次源码对应的最新构建产物，不能因为文件名、目录名或下载成功就默认版本正确。旧产物会直接造成无效测试，并浪费跨机器分发、启动和抓包的时间。

- 构建完成后先记录提交 ID、构建配置、目标平台、构建时间和产物文件大小；需要复现问题时，这些信息必须和测试记录一起保存。
- 分发前后对每个关键可执行文件或驱动包计算并核对哈希。Windows 客户端至少核对 `rust-cli` 以及实际加载的驱动/客户端包；Linux 服务端至少核对 `gateway`、`storer`、`whole` 或本轮实际启动的对应产物。
- 目标机器替换产物前先停止仍在使用旧文件的进程，确认旧进程已经退出，再下载或复制新产物。不要让正在运行的进程继续持有旧版本，同时把新版本放在另一个目录后直接开始测试。
- 替换后在目标机器上重新检查文件大小和哈希，并从目标路径执行版本/帮助信息检查；服务端还要在交互终端启动日志中记录实际启动路径，客户端要记录实际执行路径。
- 如果校验失败、目标文件没有更新、运行进程路径不明确，必须先重新分发并替换正确产物，不能继续进入联测或用该轮结果下结论。
- 旧产物可以保留作回滚，但必须使用明确的版本目录或文件名隔离，不能覆盖本轮产物，也不能把旧目录排在测试启动命令的搜索路径前面。

### 4.3 rclone 共享盘

#### 4.3.1 当前挂载

| 机器 | 盘符 | 卷标 | 文件系统 |
| --- | --- | --- | --- |
| 本机 | `Z:` | `1panel 001` | `FUSE-rclone` |
| `vm_win10` | `Z:` | `1panel 001` | `FUSE-rclone` |
| `vm_win11` | `Y:` | `my_s3 001` | `FUSE-rclone` |

#### 4.3.2 已知情况

- 你提供的信息是：该共享盘已经人工验证过可跨机器互通，一端写入、另一端可以读取。
- 共享盘表现上存在同步延迟，某一端写入后，另一端不一定会立刻看到变化，必要时要等待一小段时间并刷新目录视图。
- 共享盘不适合直接修改已有文件；直接改写时会提示无写权限。
- 共享盘更适合一次性写入新文件，例如手工粘贴一个完整文件。
- 2026-06-17 本轮 MCP 快速探测只确认到以下事实：
  - 本机与 `vm_win10` 都能看到 `Z:\joint-probe-host-20260617-074153.txt`
  - 该文件大小为 `0`，因为本轮通过 MCP 用 `Set-Content` 直接写入时返回了 `Access denied`
  - `vm_win11` 的 `Y:` 在本轮探测中没有看到这个同名探针文件；结合你的补充信息，更合理的解释是共享盘存在同步延迟或可见性刷新延迟
  - 本机、`vm_win10`、`vm_win11` 三端通过 MCP 直接向挂载盘根目录写文件时，本轮都返回了 `Access denied`

#### 4.3.3 当前结论

- 共享盘“存在挂载”这一点是确定的。
- 该共享盘已经有人工验证过的跨机互通能力，但跨机可见性可能不是实时的。
- 通过命令直接改写文件不是稳定路径，出现“无写权限”是已知现象。
- 更合适的使用方式是一次性写入完整新文件，而不是原地修改已有文件。
- 在没有补充出“已知可写目录”之前，不要把挂载盘根目录视为稳定写入路径。

#### 4.3.4 当前建议

- 产物分发的主路径仍然优先使用 `http://192.168.86.1:11000/`。
- rclone 共享盘更适合作为补充通道，尤其适合一次性投放完整产物。
- 如果某端刚写入而另一端没立刻看到，先考虑同步延迟，等待后再刷新和复查。
- 不要把共享盘当作“可原地编辑”的工作目录使用。
- 等你确认共享盘上的实际可写目录后，应把该目录路径补进本文档。

## 5. 网络与抓包

### 5.1 当前联调网络入口

- 本机通过 `VMnet1` 暴露主机侧地址 `192.168.86.1/24`。
- `vm_win10` 当前地址：`192.168.86.129`
- `vm_win11` 当前地址：`192.168.86.128`
- 当前虚拟机访问本机产物和目录列表时，统一走 `http://192.168.86.1:11000/`
- 远端服务端联调节点通过独立的远端入口提供服务端网络可达性和项目 HTTP 分发能力
- YumeDisk server 和其他服务使用 `10711-10719` 中明确分配的公网端口；Linux 服务端进程按任务需要监听对应的 `0.0.0.0:<port>`，协议可为 TCP、UDP 或两者
- `10710` 只用于 MCP，不作为 YumeDisk server 或实验服务入口
- 本机、`vm_win10`、`vm_win11` 访问远端服务时使用 `sxjc1.staticplant.top:<port>`，不使用远端节点的容器内部地址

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

1. 在本机构建目标产物，并记录提交 ID、配置、平台、时间、大小和哈希。
2. 优先通过 `http://192.168.86.1:11000/` 向目标 VM 分发文件；远端服务端节点使用 `http://sxjc1.staticplant.top:11000/` 获取项目文件和产物。
3. 停止旧版本进程，替换产物后在目标机器重新核对大小、哈希、实际启动路径和版本信息；校验不通过就重新分发，不能开始测试。
4. 如果要使用共享盘，先确认使用的是文档中约定的可写目录，而不是挂载盘根目录。
5. `gateway`、`storer`、`whole`、`rust-cli` 等常驻或交互式程序用 `terminal_*` 运行；`mkfs` 这类一次性工具在 Windows 使用 `execute_pwsh`，在远端 Linux 使用 `execute_bash`。
6. 如果要抓包，在目标流量经过的机器上使用 `Npcap + dumpcap`；同机自连选择回环接口，跨机流量选择对应实体网卡。
7. 验证结束后关闭遗留终端，并回收临时抓包文件与调试产物。

## 7. 使用约束

- 虚拟机默认不共享本机仓库工作区。
- 远端服务端联调节点通过 runner 使用 Linux 运行环境；日常联调不需要执行 Docker 管理命令。
- 远端常驻服务必须使用交互式终端，不能用一次性 `execute_bash` 作为长期服务承载方式。
- 本文档描述的是“环境事实”和“稳定入口”，不承接某一轮测试步骤或临时排障记录。
- 如果以下任一事实发生变化，应先更新本文档，再继续依赖本文档执行联调：
  - 主机 HTTP 地址、端口或绑定方式变化
  - 远端服务端联调入口、监听端口、runner 能力或 `/work` 运行目录语义变化
  - VM 名称、IP、盘符映射变化
  - `Npcap` 或 Wireshark 安装状态、抓包接口名称发生变化
  - 共享盘可写目录发生变化
  - 共享盘同步延迟或写入限制的行为发生变化
