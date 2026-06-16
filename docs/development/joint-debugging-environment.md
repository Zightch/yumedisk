# 联调环境概述

本文档定义当前多机联调环境的机器角色、访问方式、网络入口和操作约束，作为后续跨主机验证、故障路径调试和产物分发的统一参考。

更新时间：2026-06-02

## 1. 当前联调拓扑

- 本机为主开发机，仓库工作目录为 `C:\Users\Zightch\Desktop\driver`。
- 本机通过 `VMware Network Adapter VMnet1` 提供主机侧地址 `192.168.86.1/24`。
- 本机当前运行 `python -m http.server 80 --bind 0.0.0.0`，作为虚拟机下载产物和查看本机目录内容的统一 HTTP 入口。
- 虚拟机当前通过 `http://192.168.86.1` 访问本机 HTTP 目录列表，已验证 Win10 和 Win11 均可直接访问。
- 虚拟机环境通过 MCP 暴露，当前可用目标为 `vm_win10`、`vm_win11`，并各自提供 `-admin` 管理员版本。非必需场景默认只使用非管理员 MCP。

## 2. 机器角色

### 2.1 本机

- 主机名：`LAPTOP-ZIGHTCH`
- PowerShell：`7.6.2`
- 仓库目录：`C:\Users\Zightch\Desktop\driver`
- 联调相关网络：
  - `VMnet1`: `192.168.86.1/24`
  - `VMnet0`: `192.168.23.1/24`
- 当前 HTTP 分发进程：
  - 进程：`python.exe`
  - 命令：`python -m http.server 80 --bind 0.0.0.0`

### 2.2 Win10 虚拟机

- MCP 名称：`vm_win10`
- 主机名：`DESKTOP-7681BD7`
- 系统：`Microsoft Windows 10 专业工作站版`
- 版本：`10.0.19045`
- 架构：`64 位`
- PowerShell：`7.6.2`
- 当前默认目录：`C:\Users\0\Desktop`
- 已验证可访问：`http://192.168.86.1`

### 2.3 Win11 虚拟机

- MCP 名称：`vm_win11`
- 主机名：`TEST`
- 系统：`Microsoft Windows 11 专业工作站版`
- 版本：`10.0.26100`
- 架构：`64 位`
- PowerShell：`7.6.2`
- 当前默认目录：`C:\Users\0\Desktop`
- 已验证可访问：`http://192.168.86.1`

## 3. 当前可依赖能力

- 本机可以直接修改仓库代码、文档、测试脚本和构建产物。
- 两台虚拟机可以通过 MCP 执行 PowerShell、读写文件、使用交互式终端。
- 两台虚拟机可以通过本机 HTTP 入口下载驱动、可执行文件、脚本和测试数据。
- 本机管理员 PowerShell 当前可以稳定使用 `pktmon` 抓取 `VMnet1` 上 `192.168.86.x <-> 192.168.86.1:9736` 的联调流量。
- 本机仓库内已有 `tools/clean_pcap_heartbeats.py`，可对导出的 `pcapng` 做心跳清洗，去掉纯 `ConnHeartbeat` 与纯 `LinkHeartbeat` 包块。
- 当前环境适合执行以下任务：
  - 本机构建，虚拟机下载并替换产物
  - 跨主机链路联调
  - 网关、storer、client 的故障路径验证
  - Win10 / Win11 行为差异对比

## 4. 本机 `pktmon` 抓包口径

### 4.1 适用范围

- 本节只描述当前正式可复用的主机侧抓包方式。
- 当前主要用于观察 `gateway` 对外客户端端口 `9736` 的联调流量。
- 当前已验证 `pktmon` 可以稳定抓到 `VMnet1` 上 `192.168.86.x <-> 192.168.86.1:9736` 的 TCP 流量。

### 4.2 使用前提

- 必须在本机管理员 PowerShell 中执行。
- 当前主机侧抓包默认仍只针对 `VMnet1`。
- 截至 2026-06-16，当前本机 `VMware Network Adapter VMnet1` 的 `pktmon` 适配器 ID 是 `17`。
- 如果后续网卡枚举顺序变化，应先执行一次 `pktmon list`，再更新 `--comp` 的值。

### 4.3 推荐抓包命令

当前只抓 `client -> gateway` 时，推荐命令为：

```powershell
pktmon filter remove
pktmon filter add yume9736 -i 192.168.86.0/24 -t TCP -p 9736
pktmon start --capture --comp 17 --pkt-size 0 --file-name C:\Users\Zightch\Desktop\driver\tmp\pktmon-9736.etl --log-mode circular
```

说明：

- `filter add` 当前只保留 `192.168.86.0/24` 上访问 `9736/TCP` 的样本，避免抓全机噪音流量。
- `--comp 17` 当前对应 `VMnet1`。
- `--pkt-size 0` 表示抓完整包。
- `--log-mode circular` 是当前已验证可稳定落盘的模式；本轮正式联调中不再默认依赖先前出现过异常的 `memory` 模式。

### 4.4 本机 `gateway <-> storer` 抓包说明

- 如果本机 `gateway` 与本机 `storer` 使用 `127.0.0.1:9836` 直连，当前这套 `pktmon` 口径不能稳定保证看见这条链路。
- 2026-06-16 实测过一轮临时改绑：
  - `gateway.storer.listen_addr = "192.168.86.1:9836"`
  - `storer.gateway_addr = "192.168.86.1:9836"`
- 该轮日志确认 `storer` 确实以 `192.168.86.1:9836` 连回本机 `gateway`，但 `pktmon --comp 17` 的 `VMnet1` 抓包里仍未出现 `:9836` 的 `Hello / StorerRegister / Session...` 样本。
- 同一轮又补做了“`pktmon` 全组件 + 仅筛 `TCP/9836`”的对照抓包，结果仍为 `0 packets`。
- 因此，截至 2026-06-16，当前环境下**不能把本机 `gateway <-> storer` 视为 `pktmon` 可稳定观测的链路**。
- 如果后续必须抓这条本机自连边，当前更合理的方向是：
  - 改成“`gateway` 本机、`storer` 另一台 VM/主机”的跨机链路，再继续用 `VMnet1 + pktmon`
  - 或者补一套具备 loopback 能力的专用抓包方案，例如基于 `Npcap` 的本机回环抓包
- 本文档当前只记录这条约束事实，不在这里定义新的 `Npcap/loopback` 抓包步骤。

### 4.5 导出与清洗

抓包结束后，当前推荐导出链路为：

```powershell
pktmon stop
pktmon etl2pcap C:\Users\Zightch\Desktop\driver\tmp\pktmon-joint.etl --out C:\Users\Zightch\Desktop\driver\tmp\pktmon-joint.pcapng
python C:\Users\Zightch\Desktop\driver\tools\clean_pcap_heartbeats.py --input C:\Users\Zightch\Desktop\driver\tmp\pktmon-joint.pcapng --output C:\Users\Zightch\Desktop\driver\tmp\pktmon-joint.clean.pcapng
```

导出产物约定为：

- `tmp/pktmon-joint.etl`
- `tmp/pktmon-joint.pcapng`
- `tmp/pktmon-joint.clean.pcapng`

### 4.6 当前观测重点

当前通过这条抓包链路，主要观察：

- `client -> gateway` 是否呈现 `TCP -> Hello -> AuthStart / AuthFinish / SessionOpen / SessionDescribe`
- 若 `storer` 部署在另一台机器上，再观察 `storer -> gateway` 是否呈现 `TCP -> Hello -> StorerRegister -> SessionOpen / SessionDescribe`
- `rust-cli` 挂载输出中的 `raw_limit_bytes=61440`
- `9736` 流量中的 `ReadAt / WriteAt` 次数、长度和顺序
- flush 前后 `ro` 侧看到新字节的时机
- 是否存在纯心跳包块，以及清洗后的协议重组结果

### 4.7 约束

- 本节只描述当前主机侧 `pktmon` 抓包事实，不替代具体某一轮测试步骤。
- 如果后续 `gateway` 对外端口、主机网段、`VMnet1` 组件 ID 或清洗脚本路径变化，需要先更新本文档，再继续按本文档执行。

## 5. 交互式终端用法

### 5.1 适用场景

- `execute_pwsh` 适合一次性命令：执行完即返回结果，不保留进程上下文。
- `terminal_*` 适合需要持续存在的会话：启动长期运行程序、持续看日志、分多步输入命令、等待异步输出。
- 联调中如果要在虚拟机里持续跑 `gateway`、`storer`、`rust-cli`、测试程序或观察实时日志，优先使用 `terminal_*`。

### 5.2 基本流程

1. `terminal_start`
   - 创建一个 PowerShell 交互终端。
   - 可以只起一个空终端，再后续输入命令。
   - 也可以在创建时直接附带 `command` 或 `program + program_args` 启动目标进程。
2. `terminal_write`
   - 向该终端标准输入写入命令或交互内容。
   - 适合分步执行，例如先切目录，再启动程序，再输入控制命令。
3. `terminal_read`
   - 读取终端输出。
   - 联调时通常用 `incremental` 或 `lines` 方式持续拉取新增输出，避免重复读取整段历史。
4. `terminal_status`
   - 查看终端当前是否还存活、子进程是否仍在运行。
5. `terminal_close`
   - 关闭终端，必要时用 `kill=true` 一并终止其子进程。
6. `terminal_list`
   - 查看当前机器上还存在哪些已创建的终端会话，适合回收遗留进程。

### 5.3 使用建议

- 需要拿一次结果时，用 `execute_pwsh`，不要为了单条命令额外起交互终端。
- 需要后台持续运行时，用 `terminal_start` 创建独立会话，并记录 `session_id`。
- 启动服务类程序后，不要假设命令已经退出，要通过 `terminal_read` 和 `terminal_status` 确认实际状态。
- 如果一个验证场景会同时跑多个进程，建议一个进程对应一个终端，避免多个程序输出混在同一终端里。
- 结束联调后要主动 `terminal_close`，避免虚拟机里遗留后台进程影响下一轮验证。

### 5.4 当前联调中的典型用途

- 在 `vm_win10` 或 `vm_win11` 中长期运行 `gateway`、`storer`、`rust-cli`、原生测试程序。
- 在故障路径测试中，一边保持服务运行，一边分步注入停止、断链、替换驱动、重新连接等动作。
- 在程序无窗口或日志只走标准输出时，持续读取运行日志。

## 6. 使用约束

- 非必需不要使用 `vm_win10_admin`、`vm_win11_admin`。
- 虚拟机默认不共享本机仓库工作区，跨机产物分发统一走 `http://192.168.86.1`。
- 本文档只描述当前联调环境事实，不承接某一轮测试步骤、测试结果和临时排障记录。
- 如果本机 HTTP 端口、VM 网络或虚拟机名称发生变化，需要先更新本文档，再继续依赖该环境执行联调。

## 7. 推荐使用方式

1. 在本机构建目标产物。
2. 通过 `http://192.168.86.1` 让目标虚拟机下载或覆盖对应文件。
3. 在虚拟机内执行验证、收集日志和观察系统行为。
4. 如果需要跨机协同时序验证，优先固定一台作为 Win10 对照、一台作为 Win11 对照，避免在同一虚拟机中混合多个验证目标。
