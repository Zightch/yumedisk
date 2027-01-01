<div align="center">

<img src="windows/tauri-client/src-tauri/icons/icon.png" width="96" height="96" alt="YumeDisk Logo">

# YumeDisk

**面向 Windows 的用户态虚拟磁盘引擎与远程块设备系统**<br>
无需编写内核驱动，无需配置 VPN 与虚拟网卡——一套 Windows 存储栈驱动，统一承接跨公网远程磁盘、本地与虚拟机磁盘镜像，以及用户态自定义介质开发。

<p align="center">
  <img src="https://img.shields.io/badge/Windows-10%20%7C%2011%20x64-0891b2" alt="Windows 10 / 11 x64">
  <img src="https://img.shields.io/badge/Stack-Rust%20%C2%B7%20C%20%C2%B7%20Go%20%C2%B7%20Tauri-0891b2" alt="Tech Stack">
  <img src="https://img.shields.io/badge/Status-Active%20Development-0891b2" alt="Active Development">
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-MIT-0891b2" alt="MIT License"></a>
</p>

[核心特性](#核心特性) · [架构一览](#架构一览) · [快速开始](#快速开始) · [开发者接入](#开发者接入) · [对比与边界](#方案对比与边界) · [路线图](#路线图) · [源码构建](#仓库结构与源码构建) · [文档](#文档)

</div>

<!-- MEDIA SLOT [Hero]: 建议后续替换为首屏 10-14s 动图（GIF / 动画 WebP），展示“客户端点击挂载 -> Windows 资源管理器/磁盘管理器实时弹出盘符并读写”；当前使用实机截图占位 -->
<p align="center">
  <a href="./img/4.png">
    <img src="./img/4.png" alt="YumeDisk 客户端同时挂载内存盘、本地 RAW 文件盘与远程网络盘，在 Windows 资源管理器中呈现为本地磁盘 D:、E:、F:" width="100%">
  </a>
  <br>
  <sub>内存盘（D:）、本地文件盘（E:）与远程网络盘（F:）在同一客户端中统一管理，直接作为原生 Windows 磁盘出现在资源管理器中。</sub>
</p>

<table align="center" width="100%">
  <tr>
    <td align="center" width="25%"><h3>免 VPN 跨 NAT</h3>公网 Gateway + 内网 Storer 主动出站<br><sub>单机模式亦可自由指定端口</sub></td>
    <td align="center" width="25%"><h3>原生块设备</h3>经 Storport 接入 Windows 存储栈<br><sub>直接分区、格式化与随机读写</sub></td>
    <td align="center" width="25%"><h3>插件化镜像</h3><code>img-sdk</code> 统一格式插件<br><sub>已内置 RAW，第一方支持 VDI / VMDK / QCOW2</sub></td>
    <td align="center" width="25%"><h3>用户态双 SDK</h3><code>AppKernel</code> C ABI + <code>BackendRust</code><br><sub>任意字节源皆可挂成系统磁盘</sub></td>
  </tr>
</table>

> [!NOTE]
> 项目目前处于积极开发阶段。功能范围、协议细节与已验证边界以 [`docs/`](docs/README.md) 文档主线为准。

## 为什么是 YumeDisk

- **跨公网挂家里存储，不碰 VPN 和 445 端口。** 客户端通过自有单连接协议（`zydn://` / `zydns://`）接入，无需安装虚拟网卡或维护异地组网路由；服务端位于 NAT 后时可由 `Storer` 主动注册到公网 `Gateway`，有公网条件时也可单机部署并自由更换端口。
- **本地与虚拟机镜像，直接挂成系统数据盘。** 内存盘、RAW 文件盘与 `img-sdk` 格式插件镜像（当前第一方已支持 VDI / VMDK / QCOW2；其中 VDI 含 `NORMAL` / `FIXED` / `DIFF` 父子盘链）无需启动虚拟机即可进入 Windows 磁盘管理与资源管理器。
- **内核驱动我来写，存储介质你来定。** 采用 App-owned media 架构：驱动层负责 Storport SCSI 暴露与传输，实际介质完全留在用户态。通过 `AppKernel` 纯 C ABI 或 `BackendRust`，任何能按偏移读写的字节源（内存、加密容器、对象存储、自定义网络协议）都可以挂载为原生 Windows 磁盘。
- **宿主退出即清盘，不拖垮系统。** 会话由 KMDF watchdog 守护。宿主正常退出、崩溃或心跳超时后，驱动立即清理虚拟盘并结束在途 I/O，不会在系统里留下僵尸磁盘。

## 核心特性

<table>
  <tr>
    <td width="50%" valign="top">
      <!-- MEDIA SLOT [Card 1 - 跨公网远程盘]: 建议后续替换为“填地址与领盘码 -> 测试连接 -> 挂载后资源管理器读写”动图 -->
      <a href="./img/1.png"><img src="./img/1.png" alt="创建网络盘对话框：填写服务端地址、测试连接、输入领盘码并提交" width="100%"></a>
      <br>
      <b>跨公网远程块设备</b><br>
      填入服务端地址与领盘码即可挂载远端容量。内置帧边界校验、challenge-response 认证、TLS/mTLS、断线自动重连、块缓存（<code>cache</code>）与数据面压缩（<code>compact</code>）。
    </td>
    <td width="50%" valign="top">
      <!-- MEDIA SLOT [Card 2 - 本地与镜像盘]: 建议后续替换为“选择 .vdi / .img 镜像挂载 -> 资源管理器直接读写文件”动图 -->
      <a href="./img/2.png"><img src="./img/2.png" alt="Windows 磁盘管理与 YumeDisk 列表同框，显示新挂载的 64 MB 内存盘与 10 GB 文件盘" width="100%"></a>
      <br>
      <b>本地内存盘与镜像格式插件</b><br>
      统一管理内存盘（稠密/稀疏）、RAW 文件盘与 <code>yumedisk-img.&lt;format&gt;.dll</code> 插件镜像（当前第一方提供 RAW / VDI / VMDK / QCOW2）；放入同目录即可被桌面端、CLI 与 <code>yumedisk-mkfs</code> 自动发现。
    </td>
  </tr>
  <tr>
    <td width="50%" valign="top">
      <!-- MEDIA SLOT [Card 3 - 原生存储栈]: 建议后续替换为“磁盘管理器初始化/格式化 NTFS + 任务管理器实时吞吐曲线”动图 -->
      <a href="./img/6.png"><img src="./img/6.png" alt="Windows 任务管理器识别为 Zightch YumeDisk SCSI Disk Device" width="100%"></a>
      <br>
      <b>进入 Windows 原生存储栈</b><br>
      由 <code>YumeDiskSCSI</code>（Storport miniport）向上暴露为系统级 SCSI 磁盘，支持 GPT/MBR 分区与 NTFS/exFAT/FAT 格式化，所有常规 Windows 应用按标准盘符直接读写。
    </td>
    <td width="50%" valign="top">
      <!-- MEDIA SLOT [Card 4 - 服务端部署]: 建议后续替换为“Storer 启动连接 Gateway / 单机运行 + 宿主退出安全清盘”动图 -->
      <a href="./img/7.png"><img src="./img/7.png" alt="storer.exe 单机启动并输出读写与只读领盘码及客户端连接日志" width="100%"></a>
      <br>
      <b>单机 / 分布式双形态服务端</b><br>
      服务端由 Go 单二进制 <code>gateway</code> 与 <code>storer</code> 组成，跨平台支持 Linux / Windows（x64 / ARM64 / ARM），单机 <code>whole</code> 模式开箱即用，分布式模式支持 NAT 后内网主动出站。
    </td>
  </tr>
  <tr>
    <td colspan="2" valign="top">
      <!-- MEDIA SLOT [Full-Width Card - 开发者接入]: 建议后续替换为“AppKernel C 示例编译运行 / 图片盘格式化 NTFS”或“rust-cli 命令行挂载”全宽动图 -->
      <b>面向开发者的双层扩展能力：<code>AppKernel</code> + <code>img-sdk</code></b><br>
      不想写 Storport / KMDF 驱动，却想把自定义后端变成 Windows 磁盘？直接对接 <a href="windows/AppKernel/AppKernel-SDK文档.md">AppKernel 纯 C ABI</a>（支持 C / C++ 及任意 C FFI 语言）或安全 Rust 封装 <a href="windows/BackendRust/BackendRust-SDK文档.md">BackendRust</a>；只想扩展一种新镜像格式？按 <a href="docs/public/img-sdk.md">img-sdk</a> 实现 <code>img_instance</code> 并导出一个入口符号，无需修改客户端与格式化工具源码。
    </td>
  </tr>
</table>

<table>
  <tr>
    <td width="50%" valign="top">
      <b>直通与批处理双数据路径</b><br>
      可写文件盘与稠密内存盘支持直通访问介质以降低拷贝开销；网络盘、稀疏盘与插件镜像走 <code>AppKernel</code> 的 per-disk worker 与 <code>READ_BATCH</code> / <code>WRITE_BATCH</code> 批处理槽链路。
    </td>
    <td width="50%" valign="top">
      <b>离线镜像格式化工具 <code>yumedisk-mkfs</code></b><br>
      独立纯 C 跨平台命令行工具，不依赖驱动会话，直接为 RAW / VDI / VMDK / QCOW2 等插件镜像规划 GPT/MBR 分区表并格式化为 FAT16 / FAT32 / exFAT / NTFS。
    </td>
  </tr>
  <tr>
    <td width="50%" valign="top">
      <b>常驻命令行宿主 <code>rust-cli</code></b><br>
      除 Tauri 桌面端外，提供 <code>rust-cli_generic</code> 交互式命令行宿主（<code>mem</code> / <code>file</code> / <code>auth</code> / <code>devls</code> / <code>fmtls</code> / <code>compact</code> / <code>capture</code> / <code>diag</code>），适合调试、验收与协议联调。
    </td>
    <td width="50%" valign="top">
      <b>单写多读与进程内诊断 <code>YDDR</code></b><br>
      远程盘同一时刻仅允许一个活动读写会话与多个只读会话并存，写端提交后向只读端发送变更通知；内置 <code>YDDR</code> 诊断框架按需采集事件、快照与调用栈，默认不产生任何遥测上报。
    </td>
  </tr>
</table>

## 架构一览

YumeDisk 由两条可以分别使用的架构主线组成，详细图例与组件入口见 [`docs/overview/architecture.md`](docs/overview/architecture.md)：

- **App-owned**：应用持有单盘资源 `Media` 和 `Disk`，`Media` 在访问期间保持资源有效；`BackendRust` 只消费标准 ByteIO 或 Windows Section 句柄，以及独立的生命周期回调，不依赖 `Media` 类型。适合把内存、文件、镜像插件或远程介质挂成 Windows 系统磁盘的宿主。
- **ByteIO**：有限、逻辑连续、按字节随机寻址的访问契约，容量是属性，操作仅 `read_at`、`write_at`、`fill_range`、`flush`。C、Rust、Go 使用同一 56 字节描述符互调；镜像插件、分区、格式化器、缓存和网络会话都可以直接提供或消费，不要求 Media、AppKernel 或驱动。

```text
应用进程（App-owned）
  应用持有 Media（单盘资源、生命周期、接管写回）与 Disk（BackendRust）
         │ attach_media：提供 DiskAccess + 独立 DiskCallbacks
         ▼
  BackendRust
    Slot：消费 ByteIO 四操作 read_at / write_at / fill_range / flush
    Page：消费 Windows Section 句柄（handle + size_bytes），由微端口直接访问
    回调：cache_busy / adopt_pending / adopted_count / discard_pending /
          source_ptr / target_ptr / flush_page
         ▼
  AppKernel ──► YumeDiskKMDF ──► YumeDiskSCSI ──► Windows 存储栈

提供方向（箭头左侧持有资源，向右提供访问能力）
  会话（DiskSession）──► Cache ──► BackendRust
  整盘镜像（img 插件 / RAW / RAM）──► 分区 ByteIO ──► 格式化器
  Storer 后端（RAM / RAW mmap 有界内存区域，或普通文件 / 插件 ByteIO）──► 网络逻辑会话
```

- **应用管理磁盘**：`Session::create_disk` 接收 `DiskAccess::Slot` 或 `DiskAccess::Page` 和回调；删除用 `Disk::remove(RemovePolicy::Adopt/Discard)`。`Adopt` 期间内存/RAW/插件同步写回并 `flush`，Page 由 `flush_page` 确认映射与文件同步，网络盘由介质接管队列在 Cache 排空后直写远端；应用在 `adopted_count() == 0 && !cache_busy()` 或显式丢弃后才释放 `Media`。见 [`BackendRust-SDK文档`](windows/BackendRust/BackendRust-SDK文档.md) 与 [`host-media`](windows/host-media/src/media.rs)。
- **工具直接消费 ByteIO**：`yumedisk-mkfs` 的格式化核心只接收调用方的整盘 [`byteio`](byteio/include/byteio.h)，不打开文件或插件；插件提供整盘 ByteIO，分区组件提供有界分区 ByteIO，格式化器消费分区 ByteIO。最小可运行示例见 [`mkfs/examples/minimal-format/`](mkfs/examples/minimal-format/README.md)，规范见 [`byteio/SPEC.md`](byteio/SPEC.md)。
- **Page 的实际范围**：客户端 Page 仅用于可写 RAW 文件映射和页交付稠密内存盘；只读/未对齐 RAW、稀疏盘、网络盘和插件走 Slot。Storer 的 RAM 与成功映射的 RAW 使用有界内存区域，普通文件与插件使用标准 ByteIO，二者不共享平台句柄 ABI。
- **平台与验证范围**：Windows 11 x64 与 Debian 11 x64 原生实测；Linux arm64 为交叉编译并在 qemu-aarch64 下模拟运行；32 位 ARM 仅交叉编译且 Go 外部描述符返回 `UNSUPPORTED`；macOS 未验证、不在当前支持范围。逐项依据见 [`docs/overview/architecture.md`](docs/overview/architecture.md#5-平台与验证范围)。

## 快速开始

### 1. 部署远程服务端（可选，仅使用本地盘/镜像盘时可跳过）

从 `server/` 构建或获取 `storer` 与 `gateway` 二进制。首次运行会自动生成 `config.toml` 并打印领盘码（`claim_code_rw` / `claim_code_ro`）或 `gateway_token` 后退出，修改配置后再次启动即可生效。

- **单机模式（`whole`，适合本地测试或拥有公网端口映射的环境）**

  ```toml
  # config.toml
  role = "whole"
  storage_file_path = "disk.img"   # 须为已初始化的非零大小文件；或改为 ram_size = 1024 使用内存后端
  ```

  ```bash
  ./storer                         # 默认监听 127.0.0.1:9736，监听地址与端口可在配置中自由修改
  ```

- **分布式模式（`gateway + storer`，适合公网网关 + NAT 后内网存储）**
  1. 在公网机器运行 `./gateway`（默认客户端端口 `9736`、Storer 端口 `9836`），获取生成的 `gateway_token` 并启动监听。
  2. 在内网机器运行 `./storer`，将 `role` 设为 `"storer"`，填入 Gateway 地址与 `gateway_token` 后启动，由内网主动出站注册。

完整配置字段、TLS/mTLS 开关与多平台交叉编译见 [`server/README.md`](server/README.md)。

### 2. 离线制作磁盘镜像（可选）

使用 `yumedisk-mkfs` 可一步创建带分区表与文件系统的 `.img`、`.vdi`、`.vmdk` 或 `.qcow2` 镜像，直接用于服务端后端或客户端本地挂载：

```bash
yumedisk-mkfs --file-system fat32 --path disk.img --new 64
yumedisk-mkfs --file-system ntfs  --path disk.vdi --new 256
yumedisk-mkfs --file-system fat16 --path disk.vmdk --repair --yes   # 跳过修复与覆盖确认，直接修复并格式化已有镜像
yumedisk-mkfs --list                                # 查看同目录已加载的格式插件
```

- `--file-system` / `-fs` 选择文件系统，`--format` / `-fmt` 选择格式插件；旧参数 `--fs`、`-f`、`-F` 已移除。
- 已有镜像不带 `--repair` / `-r` 时先以不带 `SAFE_REPAIR` 的可写 `open` 检查且不写盘：干净镜像直接进入覆盖确认，可安全修复镜像按插件返回的 `REPAIRABLE` 状态询问是否先修复，不可修复或不支持镜像直接报错。`--yes` / `-y` 只跳过覆盖确认，不授权修复。

完整参数与各格式支持范围见 [`mkfs/README.md`](mkfs/README.md) 与 [`docs/projects/mkfs/mkfs.md`](docs/projects/mkfs/mkfs.md)。

### 3. 运行 Windows 客户端

安装由 [`windows/setup/build.ps1`](windows/setup/README.md) 构建的安装程序（会自动安装驱动包、`tauri-client.exe` 及第一方格式插件），打开 **YumeDisk**：

- **挂载本地盘**：点击右上角 `+`，选择内存盘或文件盘（支持 `.img` / `.raw` / 无后缀及同目录已加载的 `.vdi` / `.vmdk` / `.qcow2` 等插件格式）。
- **挂载远程盘**：点击右上角 `+` → 网络盘，填写服务端地址（如 `zydns://example.com:9736` 或 `127.0.0.1:9736`）与领盘码，测试连接并提交挂载。

## 开发者接入

先按目标选择入口：要把字节源挂成 Windows 磁盘，走 App-owned（`AppKernel` 或 `BackendRust` + `Media`）；只读写一段字节空间、做镜像格式化或提供存储后端，直接使用 ByteIO，不需要驱动。

### 用 ByteIO 提供或消费字节访问（C / Rust / Go）

ByteIO ABI 1 的 C 头在 [`byteio/include/byteio.h`](byteio/include/byteio.h)，行为规范在 [`byteio/SPEC.md`](byteio/SPEC.md)。C 内联函数校验版本、结构大小、范围和零长度；Rust crate 提供 `ByteIo`、`ImportedByteIo`、`export_byteio`/`release_byteio`；Go module `yumedisk/byteio` 提供 `ByteIO`、`FromC`/`Export`/`Free`，不需要 cgo。跨语言只交换 56 字节描述符，不把语言私有 trait/interface 或构造入口当 ABI。

```c
#include <byteio.h>

/* io 由提供者组件入口创建并保证有效期；这里只消费四操作。 */
byteio_status st = byteio_write_at(io, 4096, "hello", 5);
if (st == BYTEIO_STATUS_OK) {
    st = byteio_fill_range(io, 4097, 3, 0x2a);
}
if (st == BYTEIO_STATUS_OK) {
    st = byteio_flush(io);
}
```

项目内直接使用 [`byteio/`](byteio/) 的公共头和语言绑定，见 [C/Rust/Go 示例与互调测试](docs/public/byteio-sdk.md#3-跨语言示例)。对外发布 [AppKernel SDK 和 img SDK](docs/public/sdks.md)，img SDK 自带 ByteIO 头文件与规范。

### 用 `AppKernel` C ABI 挂载自定义存储介质

`AppKernel.dll` 对外暴露纯 C ABI（[`windows/AppKernel/include/appkernel.h`](windows/AppKernel/include/appkernel.h)），兼容 MSVC 与 MinGW，并可被任意支持 C FFI 的语言调用。最小槽路径（`PageDelivery = 0`）只需提供 `AK_DISK_OPS` 回调并按如下生命周期运行：

```c
#include "appkernel.h"

/* 1. 实现 AK_DISK_OPS：read_bytes / stage_write / acquire & release 写槽缓冲 / write_event_finished / on_event */
AK_DISK_OPS ops = {
    .read_bytes = my_read_bytes,
    .acquire_write_slot_buffer = my_acquire_slot,
    .release_write_slot_buffer = my_release_slot,
    .stage_write = my_stage_write,
    .on_event = my_on_event,
    .write_event_finished = my_write_finished,
};

/* 2. 打开会话并建盘（进程保持常驻并持续消费 AkWaitResponse，退出前拆除并关闭） */
AK_SESSION_HANDLE session = 0;
AK_DISK_HANDLE disk = 0;
AkOpen(&open_params, &session);
AkCreateDisk(session, &disk_params, &ops, my_media_ctx, &disk);
/* ... 响应线程循环 AkWaitResponse(session, ...) 直到退出 ... */
AkRemoveDisk(session, disk);
AkClose(session);
```

- C / C++ 完整接口规范与最小示例：[`windows/AppKernel/AppKernel-SDK文档.md`](windows/AppKernel/AppKernel-SDK文档.md)、[`windows/Layer3AppKernelProbe/README.md`](windows/Layer3AppKernelProbe/README.md)
- Rust 安全封装（`Session` / `Disk` / `DiskAccess` / `DiskCallbacks` / `Event`）：[`windows/BackendRust/BackendRust-SDK文档.md`](windows/BackendRust/BackendRust-SDK文档.md)

### 用 `img-sdk` 扩展新的磁盘镜像格式

只需包含 [`mkfs/include/img/`](mkfs/include/img/) 三个纯 C 头文件和根目录 [`byteio/include/byteio.h`](byteio/include/byteio.h)（SDK 打包提供 `include/img/byteio.h`），实现 ABI 2 的 `open`（填写 `img_instance` 的 `context`、嵌入标准 `byteio` 的 `io.size_bytes` 与四个字节操作、`resize` / `image_state` / `close` 与 `img_open_result.image_state`），导出 `yumedisk_img_plugin_entry`，编译为 `yumedisk-img.<format>.dll`（Linux 为 `.so`）放到可执行文件同目录即可被自动识别，无需修改或重编 `tauri-client`、`rust-cli` 或 `yumedisk-mkfs`。加载器拒绝 ABI 版本不匹配的插件；提供端负责并发 ByteIO 调用的实例级同步，字节访问直接调用 `byteio_read_at` / `byteio_write_at` / `byteio_fill_range` / `byteio_flush`。仅有 ByteIO 函数表不能推断 `open` 的路径、打开标志、容量、扇区大小和修复授权，这些参数由插件公开的 `img_open_request` 提供。

完整 ABI 与加载校验规则见 [`docs/public/img-sdk.md`](docs/public/img-sdk.md)。

## 方案对比与边界

不同存储工具各有所长，YumeDisk 专注的是**跨公网或用户态自定义介质的 Windows 原生块设备**场景：

| 方案 | 核心语义 | 最适合的场景 | 跨公网时的典型前提 |
| --- | --- | --- | --- |
| 云厂商网盘 | 文件存储与分享 | 备份、同步、跨平台分享文件 | 厂商客户端或专有接口 |
| WebDAV + WinFsp / rclone | 文件级远程访问 | 浏览、分享、多端读写文件 | 搭建 WebDAV 服务并处理服务端实现差异 |
| SMB | 局域网文件共享 | 家庭或办公局域网共享 | 445 端口受限，跨网通常需要 VPN 或异地组网 |
| iSCSI | 传统网络块设备 | 机房、存储网络、受控内网 | 跨公网通常需要 VPN、专用网络与额外认证加密 |
| **YumeDisk** | **用户态虚拟磁盘 / 远程块设备** | **Windows 数据盘、分区格式化、镜像直挂、自定义介质开发** | **自有单连接协议；NAT 后主动出站或单机自由指定端口** |

### YumeDisk 不会做什么

- **不支持系统盘、启动盘、分页盘。** 用户态介质在宿主退出或断线后必须安全下线，依赖用户态回包才能维持系统运行的核心卷不在设计范围内。
- **不做多人同时写入协作盘。** 远程块设备严格遵循**单写多读**（同一块盘仅允许 1 个活动读写会话 + 多个只读会话）；需要多端同时编辑同一目录文件时，请使用 SMB、WebDAV 或同步盘。
- **不接入云厂商网盘私有协议。** YumeDisk 不把文件级云盘强行包装成块设备。

### 常见问题

<details>
<summary><b>使用远程盘时，是否完全不需要端口映射？</b></summary>

视部署形态而定：家里没有公网 IP 时，可采用 `Gateway + Storer` 分布式模式，由内网 `Storer` 主动出站连到公网 `Gateway`，内网侧无需做端口映射；如果具备公网 IP 或端口转发条件，也可以直接使用单机 `whole` 模式并自由指定任意端口，不需要绑定 SMB 的 445 端口。

</details>

<details>
<summary><b>为什么客户端目前只做 Windows？</b></summary>

Linux 生态已经拥有 NBD、FUSE、iSCSI、虚拟网卡与完善的路由拼装能力；Windows 侧的网络组网与原生块设备接入割裂在不同层次，YumeDisk 的核心工作正是把这套用户态介质到 Storport 存储栈的链路打通。服务端（`gateway` / `storer`）与离线工具（`yumedisk-mkfs`）均原生支持 Linux 与 Windows。

</details>

<details>
<summary><b>目前支持哪些虚拟机磁盘镜像格式？</b></summary>

当前第一方插件已实现 **RAW**（`.img` / `.raw` / 无后缀）、**VDI**（`.vdi`，支持 `NORMAL` / `FIXED` / `DIFF` 父子盘链，不含 `UNDO`）、**VMDK**（`.vmdk`，默认创建 `monolithicSparse`，可打开 `monolithicSparse` / `monolithicFlat` / `twoGbMaxExtentSparse` / `twoGbMaxExtentFlat` 基础盘与父子差分盘；`streamOptimized`、COWD/`vmfsSparse`、seSparse 等不支持）和 **QCOW2**（`.qcow2`，仅支持 v3：standalone 基础盘与 backing 链/外部快照 overlay；v1/v2、快照、压缩、加密等不支持）。VHD、VHDX 尚未实现，任何第三方也可随时通过 [`img-sdk`](docs/public/img-sdk.md) 编写独立插件直接接入。

</details>

<details>
<summary><b>驱动签名与安全提示怎么处理？</b></summary>

当前开发阶段使用自签代码签名证书进行驱动打包测试（脚本见 [`windows/YumeDiskCert/README.md`](windows/YumeDiskCert/README.md)），安装测试签名驱动需按对应环境配置信任或测试签名模式；生产签名证书与安装体验仍在持续完善中。

</details>

## 路线图

当前限制与后续重点方向：

- [ ] **扩展更多第一方镜像格式插件**：继续推进 VHD、VHDX 支持，并跟进 VMDK / QCOW2 后续阶段（见 [`docs/projects/mkfs/mkfs.md`](docs/projects/mkfs/mkfs.md#9-后续格式计划)）
- [ ] **强化命令行与自动化体验**：完善非交互式磁盘镜像操作与脚本 / Agent 调用链路
- [ ] **公网长期稳定性与弱网打磨**：持续验证复杂公网环境下的吞吐、重连与缓存表现
- [ ] **虚拟机工作负载与安装体验**：补齐更多虚拟机数据盘兼容测试与驱动安装流程优化
- [ ] **文件管理器（仅计划）**：已编制[后续计划](docs/tmp/todo-file-manager.md)，尚未实现已有分区表解析、卷挂载与文件操作。

## 仓库结构与源码构建

| 目录 | 技术 | 职责 |
| --- | --- | --- |
| `windows/tauri-client` | Tauri 2 + Vue 3 + TS + Rust | Windows 桌面客户端、配置持久化与挂载管理 |
| `windows/rust-cli` | Rust | 常驻命令行宿主（`generic` / `tests` / `net-only`） |
| `byteio` | C / Rust / Go | ByteIO 行为规范、C 公共头、Rust crate 与 Go module，含跨语言测试提供者/消费者 |
| `windows/BackendRust` | Rust | `AppKernel` 的安全 Rust 封装与写入暂存运行时 |
| `windows/host-media` | Rust | `NetworkMedia`、`RawFileMedia`、`OtherFmtFileMedia`、内存介质实现 |
| `windows/img-host` | Rust | 桌面端与 CLI 共用的 `yumedisk-img.*.dll` 格式插件注册表 |
| `windows/host-runtime` | Rust | 宿主共享的会话槽、协议 URI 与单实例通信 |
| `windows/AppKernel` | C | 纯 C 用户态数据面内核（per-disk worker、slot 预投、批处理） |
| `windows/YumeDiskKMDF` | C (KMDF) | 控制驱动：单会话、watchdog、direct-I/O 传输 |
| `windows/YumeDiskSCSI` | C (Storport) | Storport miniport：向 Windows 存储栈暴露系统磁盘 |
| `windows/yddr` | Rust + WinAPI DLL | 进程内诊断框架：incident、调用栈采集与快照 |
| `windows/setup` / `devtidy` / `YumeDiskCert` | PowerShell / C++ / Inno Setup | 驱动证书、驱动包组装、设备管理与安装程序构建 |
| `network-core` | Rust（跨平台） | 连接管理、逻辑会话、租约与自动重连 |
| `cache` | Rust | 网络盘块缓存 crate |
| `compact` | Rust + Go | 数据面压缩 codec、版本协商与一致性测试向量 |
| `server` | Go | `cmd/gateway`、`cmd/storer` 服务端与多平台打包 |
| `mkfs` | C / C++17 | 离线镜像格式化工具 `yumedisk-mkfs` 与 `img-sdk` 第一方插件 |
| `docs` | Markdown | 协议、架构、子项目、性能验证与进度文档 |

<details>
<summary><b>环境要求</b></summary>

| 用途 | 要求 |
| --- | --- |
| 运行客户端 | Windows 10 / 11 x64 |
| 构建 Rust 组件 | Rust 1.85 或更新（使用 edition 2024） |
| 构建客户端前端 | Node.js 18 或更新、pnpm |
| 构建服务端 | Go 1.25.1 或更新（见 `server/go.mod`） |
| 构建 `mkfs` 与格式插件 | CMake 3.18 或更新、支持 C11 与 C++17 的编译器 |
| 构建驱动 | Visual Studio 2026、WDK 10.0.28000.0，x64 |
| 打包安装程序 | Windows Kits（`Inf2Cat.exe`、`signtool.exe`）、Inno Setup 6；可选 WebView2 离线安装器 |

</details>

<details>
<summary><b>构建服务端、客户端与 <code>mkfs</code></b></summary>

**服务端（`server/`）**

```bash
cd server
make                         # 按当前平台/架构生成 out/ 下的目录和二进制
make PACKAGE=1               # 额外打包为 zip / tar.gz
# 或直接构建：
go build -o gateway.exe ./cmd/gateway
go build -o storer.exe ./cmd/storer
```

**离线格式化工具与第一方插件（`mkfs/`）**

```bash
cmake -S mkfs -B build/mkfs
cmake --build build/mkfs
```

**桌面客户端（`windows/tauri-client/`）**

```powershell
cd windows\tauri-client
pnpm install
pnpm tauri dev                    # 开发运行
pnpm tauri build --no-bundle      # 发布构建（产物：src-tauri/target/release/tauri-client.exe）
```

> 不要只执行 `cargo build --release`：那样不会打包前端静态资源，启动后页面加载会失败。构建脚本会自动编译并内嵌 `yddr-winapi.dll`，并将第一方镜像插件复制到对应 profile 目录。

</details>

<details>
<summary><b>构建内核驱动与安装包</b></summary>

1. 按 `Release|x64` 构建两个驱动工程：

```powershell
msbuild windows\YumeDiskSCSI\YumeDiskSCSI.sln /t:Build /p:Configuration=Release /p:Platform=x64 /p:ApiValidator_Enable=false /m
msbuild windows\YumeDiskKMDF\YumeDiskKMDF.sln /t:Build /p:Configuration=Release /p:Platform=x64 /p:ApiValidator_Enable=false /m
```

2. 首次打包前生成自签代码签名证书（复用时无需重复执行）：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File windows\YumeDiskCert\driver\New-YumeDiskDriverCert.ps1
```

3. 组装驱动包并生成安装程序（版本号与驱动来源配置在本地 `windows/setup/config.txt`，模板见 `config.example.txt`）：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File windows\setup\build.ps1
```

产物位于 `windows/setup/output/`（`drivers/` 可直接交给 `devtidy install --package-root windows\setup\output\drivers` 验证，`YumeDisk-Setup-<version>.exe` 为安装程序）。详细说明见 [`windows/setup/README.md`](windows/setup/README.md) 与 [`windows/YumeDiskCert/README.md`](windows/YumeDiskCert/README.md)。

</details>

<details>
<summary><b>运行测试</b></summary>

```bash
# Rust 组件（在各 crate 目录下执行）
cargo test

# 服务端
cd server && go test ./...

# 压缩模块（在仓库根目录执行）
(cd compact/rust && cargo test --features bench)
(cd compact/go && go test ./...)

# mkfs 与格式插件
cmake -S mkfs -B build/mkfs && cmake --build build/mkfs
(cd build/mkfs && ctest --output-on-failure)
```

客户端发布前需按 [`docs/projects/tauri-client/diagnostics.md`](docs/projects/tauri-client/diagnostics.md) 核对 EXE 与内嵌 DLL 的 SHA-256。

</details>

## 文档

| 文档入口 | 内容概览 |
| --- | --- |
| [`docs/README.md`](docs/README.md) | 文档体系总索引 |
| [`docs/overview/`](docs/overview/README.md) | 项目范围、App-owned 与 ByteIO 架构总览、组件地图 |
| [`byteio/SPEC.md`](byteio/SPEC.md) | ByteIO 行为规范（ABI 1）与 C 公共头 |
| [`docs/protocols/`](docs/protocols/README.md) | 驱动-应用数据面协议与网络协议规范 |
| [`docs/projects/`](docs/projects/README.md) | 驱动、客户端、CLI、服务端、缓存、压缩、诊断与 `mkfs` 子项目文档 |
| [`docs/public/`](docs/public/README.md) | [ByteIO 绑定](docs/public/byteio-sdk.md)、[img 插件 ABI](docs/public/img-sdk.md) 与[开发包](docs/public/sdks.md) |
| [`windows/AppKernel/AppKernel-SDK文档.md`](windows/AppKernel/AppKernel-SDK文档.md) | `AppKernel` 纯 C ABI 宿主接入文档 |
| [`windows/BackendRust/BackendRust-SDK文档.md`](windows/BackendRust/BackendRust-SDK文档.md) | `BackendRust` 安全 Rust 宿主接入文档 |
| [`docs/validation/`](docs/validation/README.md) | 性能对比测量、VDI/mkfs 验证与排障记录 |
| [`docs/development/`](docs/development/README.md) | 开发原则、规范与工作流 |
| [`docs/progress/`](docs/progress/README.md) | 每日开发进度归档 |

## 反馈与参与

遇到问题、有新格式插件想法或使用建议，欢迎提交到 [GitHub Issues](https://github.com/Zightch/yumedisk/issues)。

## 许可证

YumeDisk 基于 [MIT License](LICENSE) 开源。

<div align="center">
<br>
<sub>YumeDisk · Windows User-Mode Virtual Disk Engine & Remote Block Device</sub>
</div>
