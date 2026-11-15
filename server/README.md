# YumeDisk Server

YumeDisk 服务端组件，提供网络磁盘的存储与网关能力。

## 组件概览

### Gateway（网关）

网关服务，作为客户端与存储端之间的中继节点。

- **客户端端口**：接受来自 YumeDisk 客户端的连接请求
- **存储端端口**：接受来自 Storer 的注册与数据平面连接
- **会话管理**：维护客户端会话与存储端的映射关系
- **数据转发**：在客户端与存储端之间转发读写请求

典型部署场景：
- 公网服务器部署 Gateway，作为流量入口
- 内网机器部署 Storer，通过 Gateway 暴露存储能力

### Storer（存储端）

存储服务，承载实际的磁盘数据。

支持两种运行模式：

| 模式 | 说明 | 适用场景 |
| - | - | - |
| `whole` | 全功能模式，直接接受客户端连接 | 单机部署、本地测试 |
| `storer` | 仅存储模式，通过 Gateway 接入客户端 | 内网穿透、分布式部署 |

## 配置文件

配置文件采用 TOML 格式。首次运行时会自动生成 `config.toml`，打印生成的领取码/令牌，并提示先配置后退出；不再交互式提问。

### Gateway 配置

配置文件示例 (`config.toml`)：

```toml
[client]
listen_addr = "0.0.0.0:9736"    # 客户端监听地址
tls_cert_file_path = "certs/client.crt"
tls_key_file_path = "certs/client.key"

[storer]
listen_addr = "127.0.0.1:9836"  # 存储端监听地址
gateway_token = "..."           # 存储端认证令牌（自动生成）
tls_cert_file_path = "certs/storer.crt"
tls_key_file_path = "certs/storer.key"
tls_ca_file_paths = []            # 非空时启用 storer mTLS
```

#### 字段说明

| 字段 | 类型 | 必填 | 默认值 | 说明 |
|------|------|------|--------|------|
| `client.listen_addr` | string | 否 | `127.0.0.1:9736` | 客户端连接监听地址 |
| `client.tls_cert_file_path` / `client.tls_key_file_path` | string | 否 | - | 成对配置时启用 client-facing TLS |
| `storer.listen_addr` | string | 否 | `127.0.0.1:9836` | 存储端连接监听地址 |
| `storer.gateway_token` | string | 是 | 自动生成 | Storer 注册认证令牌 |
| `storer.tls_cert_file_path` / `storer.tls_key_file_path` | string | 否 | - | 成对配置时启用 storer-facing TLS |
| `storer.tls_ca_file_paths` | string[] | 否 | `[]` | 验证 storer 客户端证书；非空时启用 mTLS |

### Storer 配置

配置文件示例 (`config.toml`)：

```toml
role = "storer"                    # 运行模式: whole 或 storer
storage_file_path = ""             # 存储文件路径（需为已初始化的非零大小文件）
# ram_size = 1024                  # 内存盘大小，单位 MB；与 storage_file_path 互斥
claim_code_rw = "..."              # 读写权限领取码（自动生成）
claim_code_ro = "..."              # 只读权限领取码（自动生成；删除该行即关闭只读导出）

[whole]
listen_addr = "127.0.0.1:9736"     # whole 模式下的监听地址
tls_cert_file_path = ""
tls_key_file_path = ""

[storer]
gateway_addr = "127.0.0.1:9836"    # storer 模式下的 Gateway 地址
gateway_token = ""                 # Gateway 认证令牌
tls_enabled = false                # gateway-storer TLS 的唯一开关
tls_cert_file_path = ""            # 可选 mTLS 身份
tls_key_file_path = ""
tls_ca_file_paths = []              # 追加到系统 CA 池

[network]
compression_enabled = true         # 是否启用压缩
```

#### 字段说明

| 字段 | 类型 | 必填 | 默认值 | 说明 |
|------|------|------|--------|------|
| `role` | string | 是 | `storer`（模板） | 运行模式：`whole` 或 `storer` |
| `storage_file_path` | string | 与 `ram_size` 二选一 | - | 存储文件路径；要求指向已初始化的非零大小文件 |
| `ram_size` | integer | 与 `storage_file_path` 二选一 | - | 内存盘大小，单位 MB；不落盘，进程退出后内容丢失 |
| `claim_code_rw` | string | 是 | 自动生成 | 读写权限领取码，用于客户端认证 |
| `claim_code_ro` | string | 否 | 自动生成 | 只读权限领取码；删除该行即关闭只读导出 |
| `whole.listen_addr` | string | whole 模式必填 | `127.0.0.1:9736` | 客户端监听地址 |
| `whole.tls_cert_file_path` / `whole.tls_key_file_path` | string | 否 | - | 成对配置时启用 whole listener TLS |
| `storer.gateway_addr` | string | storer 模式必填 | `127.0.0.1:9836` | Gateway 地址 |
| `storer.gateway_token` | string | storer 模式必填 | - | Gateway 认证令牌 |
| `storer.tls_enabled` | bool | 否 | `false` | 是否在 TCP 后先建立 TLS，再发送 Hello |
| `storer.tls_cert_file_path` / `storer.tls_key_file_path` | string | 否 | - | 可选 mTLS 客户端身份，必须成对配置 |
| `storer.tls_ca_file_paths` | string[] | 否 | `[]` | 追加到系统 CA 池的 gateway 根证书 |
| `network.compression_enabled` | bool | 否 | `true` | 是否启用数据压缩 |

#### 领取码说明

领取码（Claim Code）用于客户端认证与磁盘身份识别：

- **格式**：前 16 字符为磁盘 ID，后续为认证密钥
- **长度**：最少 80 字符（16 字符 ID + 64 字符密钥）
- **生成**：首次运行时自动生成，也可手动指定
- **权限**：
  - `claim_code_rw`：读写权限
  - `claim_code_ro`：只读权限（必须对应不同的磁盘 ID）

## 快速开始

### 首次运行

```bash
./storer
# 生成 config.toml，打印 claim_code_rw / claim_code_ro，然后提示：
# 配置文件已就绪，你可以先对其进行配置，程序退出
```

首次运行只生成模板，不启动服务。打开 `config.toml` 后：

- `role` 按部署方式改为 `whole` 或保留 `storer`；
- 二选一：填写 `storage_file_path`（已有非零大小镜像），或注释掉它并设置 `ram_size = 1024`；
- 不需要只读导出时，删除 `claim_code_ro` 整行；
- `storer` 模式下把 gateway 配置里的 `storer.gateway_token` 填进来。

再次启动 `./storer` 才会校验配置并进入运行。

### Whole 模式（单机部署）

```toml
role = "whole"
storage_file_path = "disk.img"     # 或 storage_file_path = "" + ram_size = 1024
```

```bash
./storer
```

注意：

- 文件后端要求镜像文件大小大于 `0`；空文件会直接报错退出；
- 内存后端不落盘，进程退出后内容丢失。

### Gateway + Storer 模式（分布式部署）

**1. 启动 Gateway**

```bash
./gateway
# 首次运行生成 config.toml，打印 gateway_token，然后退出
```

编辑 `config.toml`（监听地址、TLS 可选），再次启动 `./gateway`。

**2. 启动 Storer**

```bash
./storer
# 首次运行生成 config.toml，打印 claim_code_rw / claim_code_ro，然后退出
```

编辑 `config.toml`：

- `role = "storer"`；
- 配置 `storage_file_path` 或 `ram_size`；
- 把 Gateway 的 `storer.gateway_token` 填到 `[storer].gateway_token`；
- 如需 TLS，再填写 `[storer]` 的证书和 CA 配置。

再次启动 `./storer`。

## 打包

在 `server/` 目录执行：

```bash
make                                  # 只生成当前平台/架构的目录和二进制
make PACKAGE=1                        # 生成目录并压缩为 zip/tar.gz
make package                          # 同 PACKAGE=1
make PLATFORM=linux ARCH=amd64        # 指定平台/架构
make PLATFORM=linux ARCH=arm64
make PLATFORM=linux ARCH=arm_hf       # GOARCH=arm, GOARM=7
make PLATFORM=linux ARCH=arm          # GOARCH=arm, GOARM=5
make PLATFORM=windows ARCH=amd64
```

`PLATFORM` 和 `ARCH` 都不指定时，使用当前系统的 `GOOS/GOARCH`；当前系统是 arm 时按
`GOARM=7` 映射到 `arm_hf`，其余映射到 `arm`。不支持的组合会直接报错。

不带 `PACKAGE=1` 时只生成暂存目录：

```text
out/<platform>-<arch>/
  gateway/
    gateway(.exe)
  storer/
    storer(.exe)
```

带 `PACKAGE=1` 或使用 `make package` 时，在暂存目录之上生成：

```text
out/
  yumedisk-server-<platform>-<arch>.zip       # Windows
  yumedisk-server-<platform>-<arch>.tar.gz    # Linux
```

压缩包根目录固定为 `gateway/` 和 `storer/`。Linux 包的每个条目权限都是 `0755`，
解压后可以直接执行。`make clean` 删除当前目标的暂存目录和压缩包，`make distclean`
删除全部受支持目标的产物。

## 项目结构

```
server/
├── cmd/
│   ├── gateway/main.go      # Gateway 入口
│   └── storer/main.go       # Storer 入口
│
├── internal/
│   ├── auth/                # 认证模块
│   │   ├── claim_code.go    # 领取码生成与解析
│   │   └── challenge.go     # 挑战-响应认证
│   │
│   ├── config/              # 配置管理
│   │   └── config.go        # 配置加载与验证
│   │
│   ├── gateway/             # Gateway 核心
│   │   ├── runtime.go       # 运行时
│   │   ├── client/          # 客户端连接处理
│   │   └── storer/          # 存储端连接管理
│   │
│   ├── storer/              # Storer 核心
│   │   ├── core.go          # 存储核心
│   │   ├── whole_runtime.go # whole 模式运行时
│   │   ├── role_runtime.go  # storer 模式运行时
│   │   └── gateway/         # Gateway 连接管理
│   │
│   ├── proto/               # 协议定义
│   │   ├── header.go        # 帧头格式
│   │   ├── session.go       # 会话协议
│   │   └── compression.go   # 压缩支持
│   │
│   ├── transport/           # 传输层
│   │   └── runtime.go       # 帧读取、分类、发送调度
│   │
│   └── storage/             # 存储后端
│       └── file/            # 文件与内存后端
│
├── go.mod
└── go.sum
```

## 技术要点

### 协议设计

- **帧格式**：24 字节定长头部 + 变长负载
- **操作码**：认证（0x01-0x02）、会话（0x03-0x09）、IO（0x10-0x12）、注册（0x20-0x21）
- **压缩**：可选 zstd 压缩，减少传输体积

### 认证流程

1. 客户端发送领取码
2. 服务端返回挑战盐值
3. 客户端计算 HMAC-SHA512 证明
4. 服务端验证后建立会话

### 连接复用

- 单个 TCP 连接支持多会话
- 会话通过 Session ID 隔离
- 支持读写请求并行处理

### 高可用

- Storer 断线自动重连 Gateway
- 心跳检测维持连接活性
- 会话状态同步与恢复

## 依赖

- Go 1.25+
- [github.com/klauspost/compress](https://github.com/klauspost/compress) - zstd 压缩

## License

MIT License
