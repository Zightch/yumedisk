# YumeDisk

面向 Windows 的互联网远程块设备。客户端通过自有协议连接服务端，把远端一块存储接入 Windows 存储栈，呈现为系统可识别的磁盘。

两台设备不在同一局域网、服务端位于 NAT 后面时，不需要配置 VPN、虚拟网卡和路由，远端容量可以直接用于分区、格式化和随机读写。

> 项目处于开发阶段。功能、性能和兼容性以 `docs/` 文档主线为准。

## 它和现有方案的区别

| 方案 | 主要语义 | 更适合的场景 | 跨公网时的典型前提 |
|---|---|---|---|
| 云厂商网盘 | 文件存储与分享 | 备份、同步、分享文件 | 使用厂商客户端或公开接口 |
| WebDAV + WinFsp | 文件级远程访问 | 浏览、分享、多端读写文件 | 配置 WebDAV 服务和挂载工具 |
| SMB | 局域网文件共享 | 家庭或办公局域网 | 跨网通常需要 VPN、组网或专门网关 |
| iSCSI | 传统网络块设备 | 机房、存储网络、受控环境 | 跨网通常需要 VPN、专用网络和额外配置 |
| YumeDisk | 互联网远程块设备 | Windows 数据盘、分区、虚拟机、磁盘镜像 | YumeDisk 自有单连接协议 |

WebDAV 配合 WinFsp 可以挂载盘符、直接打开文件，适合文件分享和多端读写。差异在存储语义：WebDAV 面向文件、目录和文件操作，YumeDisk 面向扇区、块和系统磁盘。分区、格式化、原始磁盘访问不是普通 WebDAV 挂载的目标。

SMB 和 iSCSI 在局域网或受控存储网络里工作正常，难点出现在跨网段、NAT 和公网环境：用户需要先用 VPN 或组网工具把两端变成同一个局域网，再处理虚拟网卡、路由、防火墙、端口转发、门户发现和认证加密。iSCSI 的发现阶段还可能暴露服务端内部地址。YumeDisk 把这一层复杂度放进协议和服务端：

- 客户端只连接一个 YumeDisk 服务入口，地址形如 `zydn://host:port`（明文）或 `zydns://host:port`（TLS）；
- Gateway 部署在公网，Storer 可以位于 NAT 后的内网，由 Storer 主动注册到 Gateway；
- 客户端不安装虚拟网卡；
- 认证、会话、帧边界、读写请求和断线恢复由 YumeDisk 协议处理。

YumeDisk 不兼容云厂商网盘的私有协议，也不把文件级共享包装成块设备；接入云盘不在产品方向内。

### 为什么只做 Windows 客户端

Linux 已经提供了虚拟网卡、路由、VPN、NBD、iSCSI、FUSE 等拼装网络和存储的能力，不需要 YumeDisk。Windows 的难点在网络组网、虚拟网卡、路由和系统块设备接入分散在不同层次，市面上的远程磁盘工具多数只是 iSCSI 的管理界面。YumeDisk 直接接入 Windows 存储栈：

```text
Windows 侧
  tauri-client -> BackendRust -> AppKernel -> YumeDiskKMDF -> YumeDiskSCSI -> Windows storage stack

网络侧
  tauri-client == YumeDisk 协议 ==> Gateway ==> Storer ==> 文件后端 / 磁盘镜像
```

## 产品行为

挂载后 Windows 看到一块磁盘，可以分区、格式化、挂载 NTFS/exFAT 等文件系统，也可以作为受控的虚拟机磁盘或磁盘镜像使用。系统盘、启动盘、分页盘这类必须在用户态回包期间维持系统运行的核心卷不在目标范围内。

同一块远程磁盘只允许一个活动读写会话，只读会话可以多个并存：

| 模式 | 行为 |
|---|---|
| 读写 | 同一块远程磁盘只允许一个活动读写会话 |
| 只读 | 允许多个客户端同时读取，不接受写入 |

读写端提交变更后，只读会话会收到数据变化通知。通知不替代文件系统快照和应用自身的一致性机制。需要多端同时写文件时使用 WebDAV、SMB 或专门的协作系统。

协议层不把一次 TCP `recv` 当成一条完整消息：TCP 只提供字节流，YumeDisk 在应用层提供帧边界、长度校验和请求配对，处理拆包、粘包和重组。协议负责单连接入口、Gateway 与 Storer 的中继和 NAT 适配、challenge-response 认证、TLS/mTLS、会话与磁盘身份、并发读写请求、心跳与断线失效、块数据传输。

## 仓库结构

| 目录 | 技术 | 职责 |
|---|---|---|
| `windows/tauri-client` | Tauri 2 + Vue 3 + TypeScript，`src-tauri` 为 Rust | 桌面客户端、配置和挂载管理 |
| `windows/BackendRust` | Rust | 用户态宿主与介质运行时 |
| `network-core` | Rust（跨平台） | 连接、会话与自动重连 |
| `windows/AppKernel` | C | 用户态数据面、slot 预投、READ_BATCH / WRITE_ACK_BATCH |
| `windows/YumeDiskKMDF` | C（KMDF） | 控制会话、watchdog、驱动传输 |
| `windows/YumeDiskSCSI` | C（Storport） | 向 Windows 存储栈暴露系统磁盘 |
| `windows/yddr` | Rust + WinAPI DLL | 诊断框架：incident、调用栈采集、会话快照 |
| `windows/setup`、`windows/devtidy` | PowerShell、C++ | 驱动包组装、安装包与设备管理工具 |
| `compact` | Rust + Go | 数据面压缩 codec、版本协商与点对点基准座子 |
| `cache` | Rust | 网络盘块缓存 crate，供两个宿主的 `NetworkMedia` 使用 |
| `server` | Go | `cmd/gateway`、`cmd/storer`、认证、路由与转发 |
| `mkfs` | C | 离线镜像格式化工具与 `yumedisk-img.<format>` 格式插件 |
| `docs` | Markdown | 项目文档，入口为 [`docs/README.md`](docs/README.md) |

## 环境要求

| 用途 | 要求 |
|---|---|
| 运行客户端 | Windows 10 / 11 x64 |
| 构建 Rust 组件 | Rust 1.85 或更新（crate 使用 edition 2024） |
| 构建客户端前端 | Node.js 18 或更新、pnpm |
| 构建服务端 | Go 1.25.1 或更新（见 `server/go.mod`） |
| 构建 `mkfs` | CMake 3.18 或更新、支持 C11 和 C++17 的编译器 |
| 构建驱动 | Visual Studio 2026、WDK 10.0.28000.0，x64 |
| 打包安装程序 | Windows Kits（`Inf2Cat.exe`、`signtool.exe`）、Inno Setup 6；可选 WebView2 离线安装器 |

## 构建与运行

### 服务端

```bash
cd server
make                         # 按当前平台/架构生成 out/ 下的目录和二进制
make PACKAGE=1               # 再压缩成 zip/tar.gz
# 或直接构建：
go build -o gateway.exe ./cmd/gateway
go build -o storer.exe ./cmd/storer
```

首次运行时程序生成 `config.toml`、打印领取码或 `gateway_token`，然后退出；打开配置修改后再启动才会进入监听或拨号。两种部署方式：

- **单机（`whole`）**：只启动 `storer`，`role = whole`，监听 `127.0.0.1:9736` 默认端口，直接接受客户端连接。
- **分布式**：先启动 `gateway`（客户端端口默认 `9736`，Storer 端口默认 `9836`），拿到输出的 `gateway_token`；再启动 `storer`，`role = storer`，填入 Gateway 地址和 token。

`storage_file_path` 必须指向一个已初始化的非零大小文件，新建的空文件会让 Storer 启动时报错退出。镜像可以用 `mkfs` 生成：

```bash
cmake -S mkfs -B build/mkfs
cmake --build build/mkfs
build/mkfs/yumedisk-mkfs --fs fat32 --path disk.img --new 64
```

完整配置字段、领取码格式和 TLS/mTLS 开关见 [`server/README.md`](server/README.md)。

### 客户端

```powershell
cd windows\tauri-client
pnpm install
pnpm tauri dev                    # 开发运行
pnpm tauri build --no-bundle      # 发布构建
```

发布产物为 `windows/tauri-client/src-tauri/target/release/tauri-client.exe`。构建脚本会按 Cargo profile 编译 `windows/yddr` 的 `yddr-winapi.dll` 并内嵌进 EXE。

不要只跑 `cargo build --release`：那样不会产出前端资源，客户端启动后请求本地页面会失败。

### 驱动与安装包

驱动本体先按 `Release|x64` 构建：

```powershell
msbuild windows\YumeDiskSCSI\YumeDiskSCSI.sln /t:Build /p:Configuration=Release /p:Platform=x64 /p:ApiValidator_Enable=false /m
msbuild windows\YumeDiskKMDF\YumeDiskKMDF.sln /t:Build /p:Configuration=Release /p:Platform=x64 /p:ApiValidator_Enable=false /m
```

首次打包前生成自签代码签名证书，复用时不必重复执行：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File windows\YumeDiskCert\driver\New-YumeDiskDriverCert.ps1
```

再组装驱动包并打出安装程序：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File windows\setup\build.ps1
```

产物在 `windows/setup/output/`：`drivers/` 是可直接交给 `devtidy` 的 package-root，`YumeDisk-Setup-<version>.exe` 是安装程序。版本号和驱动打包来源写在本地 `windows/setup/config.txt`（已被 gitignore，模板为 `config.example.txt`），不要改 `build.ps1` 或 `YumeDisk.iss`。

只验证驱动包：

```powershell
devtidy install --package-root windows\setup\output\drivers
```

前置条件、签名链路和参数说明见 [`windows/setup/README.md`](windows/setup/README.md) 与 [`windows/YumeDiskCert/README.md`](windows/YumeDiskCert/README.md)。

## 测试

```bash
# Rust 组件，在各 crate 目录下执行
cargo test

# 服务端
cd server && go test ./...

# 压缩模块（在仓库根目录分别执行）
(cd compact/rust && cargo test --features bench)
(cd compact/go && go test ./...)

# mkfs 与格式插件
cmake -S mkfs -B build/mkfs && cmake --build build/mkfs
# 产出 yumedisk-mkfs、yumedisk-img.raw.dll/.so、yumedisk-img.vdi.dll/.so
(cd build/mkfs && ctest --output-on-failure)
```

客户端发布前需要按 [`docs/projects/tauri-client/diagnostics.md`](docs/projects/tauri-client/diagnostics.md) 核对 EXE 与内嵌 DLL 的 SHA-256，不能复用旧构建产物。

## 文档

- [`docs/README.md`](docs/README.md) —— 文档体系入口
- [`docs/overview/`](docs/overview/README.md) —— 项目范围与组件划分
- [`docs/rules/`](docs/rules/README.md) —— 长期规范
- [`docs/protocols/`](docs/protocols/README.md) —— 协议定义与消息时序
- [`docs/projects/`](docs/projects/README.md) —— 子项目文档
- [`docs/development/`](docs/development/README.md) —— 开发原则与工作流
- [`docs/public/`](docs/public/README.md) —— 公共实现文档
- [`docs/validation/`](docs/validation/README.md) —— 验证与排障
- [`docs/progress/`](docs/progress/README.md) —— 进度归档（追溯用，不随正文同步）

## 已知限制

- 公网长期运行的表现、吞吐和弱网行为仍在验证中。
- 虚拟机工作负载兼容性、驱动安装体验尚未完成验证。
- 服务端当前只承载本地文件和磁盘镜像后端。

## 反馈

问题与建议提交到仓库的 issue 区：<https://github.com/Zightch/yumedisk/issues>

## 界面预览

点击卡片可查看原图。

<table width="100%">
  <tr>
    <td width="33.33%" valign="top">
      <a href="./img/1.png">
        <img src="./img/1.png" alt="创建远程磁盘对话框" width="100%">
      </a>
      <br>
      <strong>创建远程磁盘</strong>
      <br>
      <sub>填写服务端地址、磁盘标识与授权信息，把远端容量加入待挂载列表。</sub>
    </td>
    <td width="33.33%" valign="top">
      <a href="./img/2.png">
        <img src="./img/2.png" alt="磁盘列表与磁盘管理" width="100%">
      </a>
      <br>
      <strong>统一管理本地与远程介质</strong>
      <br>
      <sub>内存盘、文件盘和远程盘放在同一列表中，显示挂载状态和容量。</sub>
    </td>
    <td width="33.33%" valign="top">
      <a href="./img/3.png">
        <img src="./img/3.png" alt="Windows 中出现系统磁盘" width="100%">
      </a>
      <br>
      <strong>挂载后进入 Windows 磁盘链路</strong>
      <br>
      <sub>挂载完成后作为新的系统数据盘出现在 Windows 中。</sub>
    </td>
  </tr>
  <tr>
    <td width="33.33%" valign="top">
      <a href="./img/4.png">
        <img src="./img/4.png" alt="远程磁盘在资源管理器中显示" width="100%">
      </a>
      <br>
      <strong>远程容量获得盘符</strong>
      <br>
      <sub>上层应用通过标准 Windows 磁盘入口访问远端数据。</sub>
    </td>
    <td width="33.33%" valign="top">
      <a href="./img/5.png">
        <img src="./img/5.png" alt="仅挂载远程磁盘的界面" width="100%">
      </a>
      <br>
      <strong>按需启用远程介质</strong>
      <br>
      <sub>不需要额外同步步骤，应用直接使用已挂载的数据盘。</sub>
    </td>
    <td width="33.33%" valign="top">
      <a href="./img/6.png">
        <img src="./img/6.png" alt="Windows 识别 YumeDisk SCSI 设备" width="100%">
      </a>
      <br>
      <strong>系统识别为磁盘设备</strong>
      <br>
      <sub>YumeDisk 进入 Windows 存储栈，而不是停留在普通文件浏览器中。</sub>
    </td>
  </tr>
</table>

## License

MIT License
