# 主题 3：Windows 虚拟机磁盘

## 定位

面向需要在 Windows 上处理虚拟机磁盘的用户和开发者：
**不必为了一个 vdi、vmdk、qcow2 文件去装 Linux、开虚拟机，或者对着图形磁盘工具一层层点界面。**

YumeDisk 提供两条路径：

- 桌面客户端：把 VMDK 等虚拟机磁盘直接挂成 Windows 本地磁盘，在文件资源管理器中操作。
- 配套命令行磁盘工具：命令完成查看分区、读写文件、挂载和卸载，方便 Agent 直接调用。

- 发布顺序：第 2 条。
- 核心钩子：Windows 处理虚拟机磁盘，还要先装 Linux 吗？
- 成片目标：约 90 秒。

## 受众

- 在 Windows 主机上使用 VMware、VirtualBox、QEMU 等虚拟机产品的用户。
- 需要检查、复制、修改 vdi / vmdk / qcow2 镜像文件的开发者与运维。
- 想让 Agent 自动处理虚拟机磁盘、不想手点图形磁盘工具的人。

## 主线

1. 普遍经验：Linux 处理 vdi、vmdk、qcow2 很方便；挂载、读写、格式化几条命令搞定。
2. 原因：Linux 有 FUSE，用户态程序就能接住文件读写；再加上“一切皆文件”，虚拟机磁盘也不过是一个文件。
3. Windows 的麻烦：为了处理一个虚拟机磁盘，还得装 Linux、开虚拟机，或者打开磁盘工具一层层点界面。
4. 转折：Windows 上不用这么麻烦。
5. 演示一：用 YumeDisk 客户端挂载 VMDK 镜像，它直接成为本地磁盘；在资源管理器中复制、打开、修改文件。
6. 演示二：用配套命令行磁盘工具查看分区、读写文件、挂载和卸载；Agent 直接调用，不用再对着 DiskGenius 这类界面点来点去。
7. 原理与定位：Linux 靠 FUSE 处理磁盘镜像；YumeDisk 把这条路搬到 Windows，让虚拟机磁盘成为系统块设备，图形界面和 Agent 都能用。
8. 边界：只挂数据盘，不碰系统盘、启动盘；支持的格式以仓库说明为准。
9. 收尾：Windows 处理虚拟机磁盘，不用先装 Linux。

## 必须讲到的点

1. Linux 侧的原因要讲清：FUSE 让用户态程序承接文件读写，加上一切皆文件，磁盘镜像天然就是一个文件。
2. 对比 Windows 时只讲“麻烦”和“要装 Linux / 点 UI”，不说 Windows 不能处理。
3. 客户端演示明确展示 VMDK 挂载后进入资源管理器；命令行演示明确展示供 Agent 调用的非交互方式。
4. 不贬低 DiskGenius 等图形工具，只强调自动化场景不需要手点 UI。
5. 只演示已经验证的格式与操作；VMDK、VDI、QCOW2 的覆盖范围以仓库说明和录制前核对结果为准。
6. 只演示数据盘，不演示系统盘、启动盘。

## 录制前核对

仓库当前 `mkfs` 文档仅列出 RAW / VDI 两个第一方插件，VMDK、QCOW2 尚未在 `mkfs` 中实现；
`tauri-client` 当前也没有“挂载 VMDK 文件”的现成公开命令。录制前必须确认或准备以下能力，再开始录屏：

- 客户端挂载 VMDK 镜像为本地磁盘的可用路径。
- 配套命令行磁盘工具的真实命令、参数和输出。
- Agent 调用命令行工具的演示脚本。
- 对应的 VMDK 测试镜像（普通数据盘，无快照链、无多文件 split）。

在能力确认前，文案不得写成“仓库已经支持所有 vdi / vmdk / qcow2 格式”。

## 不说的内容

- 不说“Windows 不能处理虚拟机磁盘”“只能装 Linux”。
- 不说“支持所有 vdi / vmdk / qcow2 变体”“所有虚拟机磁盘操作都支持”。
- 不承诺系统盘、启动盘、快照链、加密盘或极端弱网。
- 不出现真实第三方软件 Logo；图形工具界面用通用示意窗口，旁白可提 DiskGenius 这类工具名。
- 不把命令行工具描述成替代图形工具，只强调自动化和 Agent 场景。

## 技术事实出处

- 项目范围与数据盘边界：[`docs/overview/project-scope.md`](../../../overview/project-scope.md)。
- 组件分层：[`docs/overview/component-map.md`](../../../overview/component-map.md)。
- 镜像格式工具现状：[`docs/projects/mkfs/mkfs.md`](../../../projects/mkfs/mkfs.md)、
  [`docs/projects/mkfs/vdi.md`](../../../projects/mkfs/vdi.md)。
- 客户端：`windows/tauri-client`；命令行宿主参考：`windows/rust-cli`。

## 版本

| 文件 | 用途 |
| --- | --- |
| [逐字稿.md](./逐字稿.md) | 成片旁白、停顿、黑屏大字 |
| [分镜表.md](./分镜表.md) | 逐段画面、字幕、旁白和音效 |
| [素材清单.md](./素材清单.md) | 录屏、客户端与命令行素材、动画元素清单 |
