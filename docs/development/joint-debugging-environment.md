# 联调环境说明

本文档整理当前多机联调环境的机器信息、机器角色、MCP 工具、文件传输方式、抓包方式和操作约束，作为跨主机验证与故障调试的统一参考。

更新时间：2026-11-25

## 1. 机器信息

### 1.1 基础信息表

| 机器 | MCP 名称 | 主机名 | 系统 | 终端 | IPv4 | 关键盘符 |
| --- | --- | --- | --- | --- | --- | --- |
| 本机 | `localhost` | `LAPTOP-ZIGHTCH` | `Microsoft Windows 11 专业工作站版` `10.0.26200` | `pwsh 7.6.5` | `192.168.86.1`, `192.168.23.1` | `C:`, `D:`, `Z:` |
| Win10 虚拟机 | `vm_win10` | `DESKTOP-7681BD7` | `Microsoft Windows 10 专业工作站版` `10.0.19045` | `pwsh 7.6.2` | `192.168.86.129` | `C:`, `Z:` |
| Win11 虚拟机 | `vm_win11` | `TEST` | `Microsoft Windows 11 专业工作站版` `10.0.26100` | `pwsh 7.6.2` | `192.168.86.128` | `C:`, `Z:`（VMware Shared Folders，见 4.3） |
| Debian 虚拟机 | `vm_debian`（root：`vm_debian-root`） | `debian` | `Debian GNU/Linux 11 (bullseye)` | `bash` | `192.168.86.133`, `192.168.3.1` | `/home/user/vm-share`（VMware Shared Folders，见 4.4） |
| PVE Win10 虚拟机 | `pve-2500k-scnc-vm_win10` | `DESKTOP-THTKJHE` | `Windows 10 专业版` | `pwsh 7.6.4` | `lp.staticplant.top`, 端口号范围 10000-10999, 80-89, 443, 8000-8999, 9736-9739, 9836-9839 | `C:` |
| GPD Win11 实机 | `gpd_win11` | `GPD-ZIGHTCH` | `Windows 11 专业工作站版 24H2` `10.0.26100.9278` | `pwsh 7.6.5` | `gpd_pocket1` (`192.168.0.199`) | `C:` |
| 公网 linux 服务器 | `linux_server-root` |  | linux | bash | `sxjc1.staticplant.top`, 端口号范围 10711-10719 |  |

### 1.2 目录与网络补充

- 本机仓库工作目录：`C:\Users\Zightch\Desktop\driver`
- `vm_win10` 当前默认目录：`C:\Users\0\Desktop`
- `vm_win11` 当前默认目录：`C:\Users\0\Desktop`
- `vm_debian` 当前用户：`user`（uid 1000），默认目录 `/home/user`；共享目录 `/home/user/vm-share`（见 4.4）。
  Debian 11 上只有 `gcc` / `make`，没有 Go/Rust 工具链；Linux 产物在本机交叉编译后经共享目录分发，不在该机临时搭构建环境。
- `pve-2500k-scnc-vm_win10` 当前默认目录：以首次环境探查结果为准，不在探查前假定用户目录或盘符。
- `gpd_win11` 当前用户目录：`C:\Users\1`；桌面目录：`C:\Users\1\Desktop`。
- 本机联调相关网卡：
  - `VMnet1`: `192.168.86.1/24`
  - `VMnet0`: `192.168.23.1/24`
- 本机与 GPD 实机当前通过 `192.168.0.0/24` 内网互通，本机入口为 `192.168.0.100`，GPD 为 `192.168.0.199`。
- 本机另有其他地址，例如 `172.23.80.1`、`192.168.2.141`，普通 VM 联调仍主要依赖 `VMnet1`。

### 1.3 GPD 实机资源与工具基线

2026-09-04 探测结果：

- 处理器：`Intel Atom x7-Z8750 @ 1.60 GHz`，4 个逻辑处理器。
- 内存：约 `7.91 GiB`。
- `C:` 为 NTFS，容量约 `115.51 GiB`，探测时可用约 `77.37 GiB`。
- 当前 Conda 环境为 `1`，路径 `C:\Users\1\.conda\envs\1`；Conda `26.7.1`，Python `3.14.7`。
- 未发现 Git、Rust、Node.js、pnpm、CMake、Ninja、Visual Studio 或 Windows SDK，因此默认只运行本机构建并分发的产物，不在该机临时搭建构建环境。
- 未安装 Npcap 和 Wireshark，当前不能直接承担抓包任务。
- `YumeDiskKMDF` 和 `YumeDiskSCSI` 驱动均已安装并处于运行状态。
- `C:\Users\1\.yumedisk` 已存在，包含客户端配置、YDDR DLL 和日志目录；桌面已有 `tauri-client.exe`。

该机属于低性能实机。CIM、Conda 环境枚举等系统命令可能明显慢于其他联调主机，使用时遵循以下约束：

- 避免同时执行多个构建、系统枚举、压测或日志分析任务。
- 一次只启动必要的被测进程和观测工具，避免观测行为本身显著改变调度结果。
- 为启动、停止和环境探测预留更长超时；单次命令变慢不能直接判定 MCP、应用或网络失联。
- 吞吐和延迟结果需要结合低功耗 CPU 与无线网络解释，不与桌面主机或虚拟机做无条件横向比较。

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
- `vm_debian`：
  - Linux 服务端验证机
  - 承载 Linux 版 `storer` / `gateway`，验证 Linux 上的协议、压缩和 `TCP_INFO` 容量估计
  - 与本机的 Windows 客户端组成跨机链路，做 Linux 服务端 / Windows 客户端对照
- `pve-2500k-scnc-vm_win10`：
  - 新增的 Win10 联调验证机
  - 可承载 `gateway`、`storer`、`rust-cli`、驱动或原生测试程序
  - 通过 `lp.staticplant.top` 访问主机侧 HTTP、YumeDisk server 和 custom 联调端口
  - 当前用于替代关机状态的 `vm_win10` / `vm_win11` 承担实际测试
- `gpd_win11`：
  - 内网 Win11 低性能实机验证入口
  - 适合验证客户端、驱动和网络盘在弱 CPU、低调度余量环境中的运行行为
  - 默认只运行已构建产物，不承担仓库构建或抓包
  - 通过内网域名 `gpd_pocket1` 从本机访问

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
| `localhost-admin` | 管理员权限 | 需要管理员权限的本机动作 |
| `vm_win10` | 普通权限 | Win10 虚拟机联调入口 |
| `vm_win10-admin` | 管理员权限 | Win10 虚拟机管理员动作 |
| `vm_win11` | 普通权限 | Win11 虚拟机联调入口 |
| `vm_win11-admin` | 管理员权限 | Win11 虚拟机管理员动作 |
| `vm_win11-uia` | UI Automation | Win11 前台窗口与控件操作（见 3.5） |
| `vm_debian` | 普通权限 | Debian 11 虚拟机联调入口（Linux 服务端对照） |
| `vm_debian-root` | root 权限 | Debian 11 虚拟机管理员动作（抓包、内核参数、端口绑定） |
| `linux_server-root` | root 权限 | 公网 linux 服务器任何动作 |
| `pve-2500k-scnc-vm_win10` | 普通权限 | PVE 上新增的 Win10 联调虚拟机 |
| `pve-2500k-scnc-vm_win10-admin` | 管理员权限 | PVE Win10 联调虚拟机管理员动作 |
| `gpd_win11` | 普通权限 | GPD Win11 实机日常联调入口 |
| `gpd_win11-admin` | 管理员权限 | GPD Win11 实机驱动、服务等管理员动作 |

### 3.2 共同能力

以上 MCP 目标当前都提供以下能力：

- `read_file`
- `edit_file`
- `execute_pwsh/bash`
- `terminal_start`
- `terminal_read`
- `terminal_write`
- `terminal_status`
- `terminal_list`
- `terminal_close`

### 3.3 使用约定

- 所有提权入口（`*-admin`、管理员终端、管理员启动的 GUI/进程等）非必要情况不得使用；优先普通 MCP 和非管理员进程。
- 服务端联调**优先使用内存介质**（`ram_size`）；只有专门验证文件后端、缓存落盘或存储 I/O 时才使用 `storage_file_path`。网络盘/cache 链路测试默认不要把服务端磁盘 I/O 叠加进结论，使用文件后端时要在记录里单独标注。
- 非必需场景默认只使用非管理员 MCP。
- 一次性命令优先用 `execute_pwsh/bash`。
- 需要长期运行程序、持续看日志、分步交互时使用 `terminal_*`。
- 如果一个验证场景会同时跑多个进程，建议一个进程对应一个终端会话。
- 联调结束后要主动关闭遗留终端，避免影响下一轮验证。
- 清理联调残留进程时，不要误杀承载 MCP 的常驻进程。
  - 当前已知需要保护的典型例子包括：
    - `runner_pwsh.exe --port 801x`
    - `runner_bash.exe --port 801x`
    - `runner_pwsh.py`
    - `runner_bash.py`
  - 还要保护承载产物下发的 `python -m http.server`。
    - 本机当前典型例子：
      - `python.exe -m http.server 11000`
- `vm_win10`、`vm_win11` 如果也临时承担 HTTP 分发，同样不要把对应 `python.exe -m http.server ...` 当作普通测试残留进程清掉。
  - `pve-2500k-scnc-vm_win10` 上的 MCP runner、HTTP 服务和联调常驻进程同样属于保护对象；清理时必须按会话、PID 或命令行全文精确处理。
  - `gpd_win11` 上的 `runner_pwsh.exe` 是 MCP 入口，不能在清理客户端或测试进程时一并终止。
  - 如果这些进程被清掉，对应 MCP 会直接断开，后续无法继续通过该目标执行命令。
  - 清理进程时应优先按测试程序名、目标命令行或终端会话 ID 精确回收，不要做宽泛的 `python.exe` / `runner.exe` 全量清杀。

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

以下程序或场景，默认适合使用 `execute_pwsh/bash`：

- `mkfs`
- 其他一次性执行、执行完即可返回结果的命令行工具
- 只需要拿一次标准输出或退出码的短命令

原因：

- 这类命令通常是“执行一次 -> 返回结果 -> 退出”，不需要保留进程上下文。

### 3.5 Win11 前台 UIA（`vm_win11-uia`）

`vm_win11-uia` 是 Win11 虚拟机上的 Windows UI Automation MCP，用于 Agent 自行驱动前台 GUI，
不必默认等人手点客户端。与 `vm_win11` / `vm_win11-admin` 的分工：

| 通道 | 职责 |
| --- | --- |
| `vm_win11-uia` | 窗口发现与附着、控件查找、Invoke / SetValue、条件等待、必要时截图、剪贴板 |
| `vm_win11` | 启动/停止进程、读写配置与日志、普通权限脚本、终端中的 gateway/storer/fault proxy |
| `vm_win11-admin` | 需要提升权限的驱动、设备或协议次实例场景 |

入口与会话：

- MCP 入口示例：`http://192.168.86.128:8016/mcp`（以当前 runner 实际端口为准）。
- UIA 进程须与交互桌面同属同一 console session，才能看见桌面窗口。
- 典型附着：`ui_attach_window`，定位 `name=tauri-client`、`class_name=Tauri Window`。
- WebView2 / Vue 内容的 `framework_id` 多为 `Chrome`；浅层 `ui_get_control_tree` 主要看到
  壳层 chrome，业务控件要用 `ui_find_controls` 按 Name / ControlType / `class_name` 深查。

常用能力（2026-10-14 在 `tauri-client` 上已实测）：

- 按钮 `ui_invoke`：如 `添加磁盘`、`N 网络盘`、`测试连接`、`添加`、`提交`。
- 启用态输入框 `ui_set_value`：如 `服务器地址 …` 的 `el-input__inner`。
- `ui_wait_for`：等待控件出现、消失、启用或禁用。
- 读 Name / value / is_enabled / is_offscreen 做状态判定。
- `ui_screenshot`：仅在需要时核对画面（见下方观测约定）。

#### 3.5.1 前台观测约定（文本优先，截图兜底）

默认用 UIA **枚举控件的文本化反馈**判断界面状态，不要每一步都截图。

优先读取并依据：

- 控件 `name`、`control_type`、`class_name`、`is_enabled`、`is_offscreen`
- Edit 的 `value`
- 可见 Text / 状态文案（例如连接徽章、错误提示、磁盘卡片标题与副标题）
- 按钮启用/禁用与草稿计数等结构化字段

仅在以下情况再调用 `ui_screenshot`：

- 文本枚举与业务预期矛盾，需要对照实际像素
- 关键层、滚动、遮挡或 offscreen 导致关键控件 Name/树结构不清晰
- 瞬时 toast / 动画态，文本来不及读到
- 用例收尾需要一张归档证据图（写入 `Z:\share\uia_shots\` 等约定目录）

截图是辅助证据，**不能**单独作为通过依据。结论仍须交叉：UIA 文本状态、代理
`fault` / `routes` / `stats`、配置文件（如 `C:\Users\0\.yumedisk\client.json`）以及必要日志。

#### 3.5.2 操作范围

- UIA MCP **不提供**物理鼠标/键盘注入、OCR、坐标点击或拖拽。无 Pattern 时不得用坐标兜底。
- 填表主路径是 `ValuePattern` 的 `ui_set_value`；不要把 Ctrl+V 当主路径。
- 产品可能在“测试连接成功”前禁用 `磁盘名称`、`领盘码` 等；此时 SetValue 失败是业务门闩，
  须先完成测试连接再填。
- 控件 Name 会随状态变化（例如 `服务器地址 尚未测试` → `服务器地址 已连接 · …`）。
  定位优先用固定的 Name、`control_type` 和 Element Plus `class_name`；查找 Edit 时若结果偏少，
  打开 `include_offscreen`，对话框顶部字段常被标成 offscreen 但仍可 SetValue / Invoke。
- 对话框底部 `提交` / `取消` 也可能 `is_offscreen=true`，仍可对已取得的 `element_ref` 直接
  `ui_invoke`。
- Element Plus 弹出层可能是 `ToolTip` / `el-popper`；菜单项仍可作为 Button Invoke。
- 瞬时 toast 须在出现窗口内立刻 `ui_find_controls`；不能假设长驻。文本读不到再截图。
- fault proxy 的 `fault set` / `fault clear` / `stats` 走承载该代理的 `terminal_write` 交互
  shell（stdin 命令），不是对脚本再开一套 CLI 参数入口。

#### 3.5.3 与文件交换的配合

- 前台驱动产生的归档截图、临时配置快照优先写入 `Z:\share\uia_shots\` 或 `Z:\share\` 下
  本轮子目录；本机从 `C:\Users\Zightch\Desktop\VM\win11\share\` 读取（见 4.3）。
- 构建与分发 `tauri-client.exe` 仍按 4.3；UIA 只负责前台操作，不替代产物 SHA-256 校验。

## 4. 文件传输

### 4.1 主机 HTTP 分发

- 当前本机文件服务器入口：`http://192.168.86.1:11000/`
- 当前本机文件服务器根目录：`C:\Users\Zightch\Desktop`
- `11000` 仅表示本机当前分发服务的监听端口；实际访问入口以目标机器能连通的地址为准。
- `pve-2500k-scnc-vm_win10` 获取本机桌面文件时，统一使用 `http://sxjc1.staticplant.top:11000/`；该入口的根目录仍是本机桌面。
- `gpd_win11` 获取本机桌面文件时，统一使用内网入口 `http://192.168.0.100:11000/`；2026-09-04 已实测返回 HTTP 200。
- 新增 PVE 主机可通过 `http://lp.staticplant.top:<http-port>/` 访问公开 HTTP 入口；公开 HTTP 端口范围为 `80-89`、`443` 和 `8000-8999`，具体端口必须先探测，不得假定某个端口一定承载当前目录。
- 当前监听进程：
  - 进程名：`python.exe`
  - 进程路径：`C:\Users\Zightch\.conda\envs\zightch\python.exe`
- 目标主机分发前必须先做连通性、HTTP 状态码、目录根路径和产物 SHA-256 校验；不能因为 HTTP 返回成功就默认下载的是最新构建产物。

适用场景：

- 从本机构建后向 VM 分发驱动、可执行文件、脚本和测试数据
- 在 VM 中快速查看本机目录内容
- 不共享仓库工作区时的统一下载入口

在本机 `11000` 服务下，仓库中的相对路径以桌面为根。例如本项目位于桌面 `driver` 目录时，分发 URL 使用：

```text
http://192.168.86.1:11000/driver/<relative-path>
```

向 `pve-2500k-scnc-vm_win10` 分发时，若 `11000` 不在该主机可达端口范围内，应使用 `lp.staticplant.top` 上已开放的 HTTP 端口，先通过目录探查确定实际文件入口，再下载并校验。

`pve-2500k-scnc-vm_win10` 回传文件时，统一在该主机的交互式终端中使用 `10402` 端口启动临时 HTTP 服务：

```powershell
python -m http.server 10402 --bind 0.0.0.0 --directory <directory>
```

本机通过 `http://sxjc1.staticplant.top:10402/<path>` 获取 PVE 回传文件。该转发链路使用 IPv4；绑定 `0.0.0.0`。临时服务必须使用交互式终端保持常驻，验证结束后关闭对应终端；回传文件仍需校验大小和 SHA-256，不能仅凭 HTTP 下载成功就认为拿到的是所需文件。

`gpd_win11` 回传文件时，同样在交互式终端中启动临时 HTTP 服务：

```powershell
python -m http.server 10402 --bind 0.0.0.0 --directory <directory>
```

本机通过 `http://gpd_pocket1:10402/<path>` 获取文件。2026-09-04 已使用 GPD 桌面目录完成双向连通验证，域名解析为 `192.168.0.199` 且 HTTP 返回 200。验证结束后必须关闭对应终端；回传产物仍需核对大小和 SHA-256。

### 4.2 rclone 共享盘

#### 4.2.1 当前挂载

| 机器 | 盘符 | 卷标 | 文件系统 |
| --- | --- | --- | --- |
| 本机 | `Z:` | `1panel 001` | `FUSE-rclone` |
| `vm_win10` | `Z:` | `1panel 001` | `FUSE-rclone` |
| `vm_win11` | （2026-10-14 探测时未挂载 rclone；`Z:` 已改作 VMware Shared Folders，见 4.3） | — | — |

#### 4.2.2 已知情况

- 你提供的信息是：该共享盘已经人工验证过可跨机器互通，一端写入、另一端可以读取。
- 共享盘存在同步延迟，某一端写入后，另一端不一定会立刻看到变化，必要时要等待一小段时间并刷新目录视图。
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
- 通过命令直接改写文件不是可用的写入路径，出现“无写权限”是已知现象。
- 更合适的使用方式是一次性写入完整新文件，而不是原地修改已有文件。
- 在没有补充出“已知可写目录”之前，不要认为挂载盘根目录可以写入。

#### 4.2.4 当前建议

- 本机与 `vm_win11` 之间交换构建产物、日志和截图时，优先使用 4.3 的 VMware 共享文件夹。
- 对 `vm_win10`、PVE、GPD 等没有本机共享文件夹映射的目标，继续使用 `http://192.168.86.1:11000/` 或对应 HTTP 入口。
- rclone 共享盘更适合作为跨机补充通道，尤其适合一次性投放整个产物。
- 如果 rclone 一端刚写入而另一端没立刻看到，先考虑同步延迟，等待后再刷新和复查。
- 不要把 rclone 共享盘当作“可原地编辑”的工作目录使用。

### 4.3 本机 ↔ vm_win11 VMware 共享文件夹

本机与 `vm_win11` 已通过 VMware 共享文件夹互通，作为双方交换构建产物、日志、截图和小型测试数据的**默认通道**。2026-10-14 已用探针文件完成主机写入、虚拟机读取的双向可见性与 SHA-256 一致性核对。

| 端 | 路径 | 说明 |
| --- | --- | --- |
| 本机 | `C:\Users\Zightch\Desktop\VM\win11\share` | 主机侧共享根目录 |
| `vm_win11` | `Z:\share` | 虚拟机侧同一目录；`Z:` 的 DisplayRoot 为 `\\vmware-host\Shared Folders` |

约定：

- 两端指向同一共享目录。本机写入 `C:\Users\Zightch\Desktop\VM\win11\share\...` 后，虚拟机侧按 `Z:\share\...` 读取；虚拟机写入后本机同路径可见。
- 本机与 `vm_win11` 之间分发 `tauri-client.exe`、驱动包、日志、截图、故障代理配置和小型测试数据时，优先走本通道，不再默认走 4.1 的 HTTP `11000`。
- 分发后仍须核对文件大小和 SHA-256；共享文件夹只解决传输路径，不替代产物身份校验。
- 不要把仓库工作区直接映射成共享根目录后在虚拟机里改代码；代码修改仍在本机仓库完成，再把构建产物放入共享目录。
- 需要给 `vm_win10`、PVE、GPD 或其他没有本机 VMware 共享映射的主机分发时，仍使用 4.1 的 HTTP 入口。
- 注意与 4.2 rclone 的盘符区分：本机 rclone 仍可能占用 `Z:`（`1panel 001`），那是另一套挂载；`vm_win11` 上的 `Z:` 专指 VMware Shared Folders，不要把两端的 `Z:` 当成同一 rclone 卷。

示例：

```text
本机构建产物放入：
C:\Users\Zightch\Desktop\VM\win11\share\tauri-client.exe

虚拟机读取 / 复制到桌面：
Copy-Item Z:\share\tauri-client.exe $env:USERPROFILE\Desktop\tauri-client.exe -Force
```

虚拟机回传日志或截图示例：

```text
虚拟机写入：
Z:\share\uia_shots\m7-result.png

本机读取：
C:\Users\Zightch\Desktop\VM\win11\share\uia_shots\m7-result.png
```

### 4.4 本机 ↔ vm_debian VMware 共享文件夹

2026-11-10 探测：`vm_debian` 的 VMware 共享文件夹已启用且可写（guest 侧
`vmhgfs-fuse`，`user` uid 1000 可写）。

| 端 | 路径 | 说明 |
| --- | --- | --- |
| 本机 | `C:\Users\Zightch\Desktop\VM\debian13\share` | 主机侧共享根目录 |
| `vm_debian` | `/home/user/vm-share` | 虚拟机侧同一目录 |

约定：

- 两端指向同一共享目录；本机放入文件后，guest 侧按 `/home/user/vm-share/...` 读取。
- Linux 产物在本机交叉编译后放入共享目录，例如：
  `GOOS=linux GOARCH=amd64 go build -o C:/Users/Zightch/Desktop/VM/debian13/share/storer-linux ./cmd/storer`。
  guest 侧复制到 `/home/user` 下再运行，不要直接在 `vmhgfs-fuse` 上跑常驻进程。
- `vm_debian` 没有 Go/Rust 工具链，只有 `gcc` / `make`；不要在该机上临时搭构建环境。
- 分发后核对文件大小和 SHA-256；共享文件夹只解决传输路径，不替代产物校验。
- 该机同时有其他共享内容（pcap、内核/根文件系统镜像等），不要把整个共享目录当仓库工作区。

## 5. 网络与抓包

### 5.1 当前联调网络入口

- 本机通过 `VMnet1` 暴露主机侧地址 `192.168.86.1/24`。
- `vm_win10` 当前地址：`192.168.86.129`
- `vm_win11` 当前地址：`192.168.86.128`
- `vm_debian` 当前地址：`192.168.86.133`（VMnet1）；另有 `192.168.3.1`（VMnet2）
- `vm_win11` 与本机交换产物时优先走 4.3 的 VMware 共享文件夹；其他普通 VM 访问本机产物和目录列表时，统一走 `http://192.168.86.1:11000/`；PVE Win10 使用 `lp.staticplant.top` 的实际可达 HTTP 端口。
- GPD Win11 位于本机内网，使用 `gpd_pocket1` 访问，当前解析为 `192.168.0.199`；GPD 获取本机产物走 `http://192.168.0.100:11000/`。
- `pve-2500k-scnc-vm_win10` 的主机侧统一域名为 `lp.staticplant.top`。
- 该主机公开端口范围：
  - HTTP：`80-89`、`443`、`8000-8999`
  - YumeDisk server：`9736-9739`、`9836-9839`
  - custom：TCP 与 UDP 均可用，端口 `10000-10999`
- 上述端口范围只说明允许探测的范围，不说明具体服务固定绑定在哪个端口；每轮联调必须先用连通性检查确认实际 listener。
- `pve-2500k-scnc-vm_win10` 预装 Conda。进入该主机后先执行 `conda env list`、`conda info` 和 `Get-Command conda`，确认存在名为 `0` 的环境，再执行 `conda activate 0` 或使用 `conda run -n 0`；禁止直接修改 `base`，也禁止在未确认环境的情况下构建或运行测试程序。

### 5.2 `Npcap` 抓包方式

- 抓包统一使用 `Npcap`，命令行入口使用 Wireshark 自带的 `dumpcap.exe`。
- 抓包应在目标流量实际经过的机器上进行；当前主要用于观察 `gateway` 对外客户端端口 `9736` 的联调流量。
- `gpd_win11` 当前未安装 Npcap/Wireshark。需要观测该机网络流量时，优先在链路另一端或网关侧抓包；确需 GPD 本机抓包时应先单独补齐工具并重新确认文档基线。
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
- `-i '\Device\NPF_Loopback'` 显式选择 Npcap 回环接口，不依赖可能变化的数字序号。
- `-f 'tcp port 9736'` 只保留 `9736/TCP` 样本，避免抓取无关流量。
- `-s 0` 表示抓取整包。
- 抓包应在交互终端中运行，验证结束后用 `Ctrl+C` 停止并等待文件正常写完。

### 5.3 当前抓包范围

- 同一台 Windows 机器上的本机自连链路统一使用 `\Device\NPF_Loopback` 抓取，包括域名解析到 `127.0.0.1` 的场景。
- 跨机器链路应先用 `dumpcap -D` 找到流量实际经过的实体网卡，再通过 `-i` 指定该接口。
- 如果一轮验证同时包含回环和跨机流量，应分别启动抓包会话并分别落盘，避免遗漏链路或混淆接口划分。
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

- `zydn` 的 `client -> gateway` 是否呈现 `TCP -> Hello -> AuthStart / AuthFinish / SessionOpen / CompactRenegotiate / SessionResume / SessionDescribe`
- `zydns` 的 `client -> gateway` 是否呈现 `TCP -> TLS`，握手完成后是否持续产生 TLS 应用数据记录
- 若 `storer` 部署在另一台机器上，再观察 `storer -> gateway` 是否呈现 `TCP -> Hello -> StorerRegister -> SessionOpen / CompactRenegotiate / SessionResume / SessionDescribe`
- `rust-cli` 挂载输出中的 `raw_limit_bytes=61440`
- `9736` 流量中的 `ReadAt / WriteAt` 次数、长度和顺序
- flush 前后 `ro` 侧看到新字节的时机
- 心跳包块清洗前后的协议重组结果

### 5.6 磁盘抓包与离线过滤

需要把“系统读写请求”和“网络 `ReadAt` / `WriteAt`”对齐时，客户端用 `rust-cli`：

```text
debug capture start path=C:\Temp\diskcap.ydcap
debug capture stop
debug capture status
```

- 抓包只覆盖当前进程里的网络盘，记录 `Media::read_locked` / `write_locked` 的
  操作、偏移、长度、数据、墙钟起止时间和耗时。
- 服务端同时在目标网卡抓 `tcp port 9736`，两边都记录开始/结束墙钟时间。
- 抓包文件拿回仓库后，用离线分析工具过滤控制帧和心跳：

```bash
python -I tools/analyze_yumedisk_io.py --disk-cap tmp/diskcap.ydcap
python -I tools/analyze_yumedisk_io.py --pcap tmp/server.pcap --csv tmp/io.csv
```

- pcap 解析只处理 `zydn://` 明文；`zydns://` 只能统计 TCP 字节和时序，不能直接
  读 opcode。
- 方向输出固定写 `C->S` / `S->C`，不写裸“上行/下行”。
- 需要把写偏移映射到 NTFS 文件/属性时，在服务端镜像所在机器上运行：

  ```bash
  python3 tools/analyze_ntfs_writes.py \
      --image /dev/shm/yumedisk-analysis.img \
      --ydcap s3-cf-r1.ydcap
  ```

  工具只读打开镜像，解析 MBR 分区、`$MFT` run 和非常驻属性；不要把它指向正在被
  storer 写入的镜像做结论，分析前先停 storer 或使用只读副本。

## 6. 推荐工作流

1. 在本机构建目标产物。
2. 向 `vm_win11` 分发时，优先把产物放入本机 `C:\Users\Zightch\Desktop\VM\win11\share\`，虚拟机从 `Z:\share\` 读取并校验大小与 SHA-256；向 `vm_win10` 等普通 VM 分发时走 `http://192.168.86.1:11000/`；GPD 使用 `http://192.168.0.100:11000/`；向 `pve-2500k-scnc-vm_win10` 分发时使用 `lp.staticplant.top` 的实际可达 HTTP 端口；向 `vm_debian` 分发 Linux 产物时，本机交叉编译后放入 `C:\Users\Zightch\Desktop\VM\debian13\share\`，guest 从 `/home/user/vm-share/` 读取并校验。
3. 如果要使用 4.2 的 rclone 共享盘，先确认使用的是文档中约定的可写目录，而不是挂载盘根目录；不要把本机 rclone 的 `Z:` 与 `vm_win11` VMware 的 `Z:\share` 混用。
4. 在 `pve-2500k-scnc-vm_win10` 上确认并切换到 Conda `0` 环境；不要直接动 `base`。
5. 在 `gpd_win11` 上默认使用现有 Conda `1` 环境和已分发产物，不并行运行重型环境枚举、构建和压测任务。
6. `gateway`、`storer`、`rust-cli`、fault proxy 等常驻或交互式程序用 `terminal_*` 运行；`mkfs` 这类一次性工具直接用 `execute_pwsh`。
7. 需要操作 Win11 上 `tauri-client` 等 GUI 时，用 `vm_win11-uia` 附着窗口；默认靠控件文本枚举判断状态，仅在 3.5.1 约定的情况下截图。
8. 如果要抓包，在目标流量经过的机器上使用 `Npcap + dumpcap`；同机自连选择回环接口，跨机流量选择对应实体网卡。
9. 验证结束后关闭遗留终端，并回收临时抓包文件与调试产物。

## 7. 使用约束

- 虚拟机默认不共享本机仓库工作区；本机与 `vm_win11` 仅通过 4.3 的 `share` 子目录交换产物，不把仓库根目录映射进虚拟机。
- 本文档描述的是“环境事实”和“可用入口”，不承接某一轮测试步骤或临时排障记录。
- 如果以下任一事实发生变化，应先更新本文档，再继续依赖本文档执行联调：
  - 主机 HTTP 地址、端口或绑定方式变化
  - VM 名称、IP、盘符映射变化
  - 本机 ↔ `vm_win11` VMware 共享文件夹路径、盘符或 DisplayRoot 变化
  - `vm_win11-uia` 的 MCP 入口、会话模型或 3.5 节操作范围发生变化
  - `Npcap` 或 Wireshark 安装状态、抓包接口名称发生变化
  - rclone 共享盘可写目录发生变化
  - rclone 共享盘同步延迟或写入限制的行为发生变化
  - `pve-2500k-scnc-vm_win10` 的 MCP 名称、Conda 环境、`lp.staticplant.top` 端口范围或可达性发生变化
  - `gpd_win11` 的 MCP 名称、内网域名、地址、Conda 环境、工具基线或 HTTP 分发路径发生变化
- `vm_debian` 是 Debian 11（glibc 2.31），没有 Go/Rust 工具链；只运行本机交叉编译的 Linux 产物，不在 guest 上原地构建或修改仓库。
