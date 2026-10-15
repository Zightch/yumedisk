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

配置文件采用 TOML 格式，首次运行时会自动生成并交互式提示输入必要字段。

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
storage_file_path = "disk.img"     # 存储文件路径（需为已初始化的非零大小文件）
claim_code_rw = "..."              # 读写权限领取码（自动生成）
claim_code_ro = "..."              # 只读权限领取码（可选）

[whole]
listen_addr = "127.0.0.1:9736"     # whole 模式下的监听地址
tls_cert_file_path = "certs/whole.crt"
tls_key_file_path = "certs/whole.key"

[storer]
gateway_addr = "127.0.0.1:9836"    # storer 模式下的 Gateway 地址
gateway_token = "..."              # Gateway 认证令牌
tls_enabled = false                 # gateway-storer TLS 的唯一开关
tls_cert_file_path = "certs/storer-client.crt" # 可选 mTLS 身份
tls_key_file_path = "certs/storer-client.key"
tls_ca_file_paths = []               # 追加到系统 CA 池

[network]
compression_enabled = true         # 是否启用压缩
```

#### 字段说明

| 字段 | 类型 | 必填 | 默认值 | 说明 |
|------|------|------|--------|------|
| `role` | string | 是 | `whole` | 运行模式：`whole` 或 `storer` |
| `storage_file_path` | string | 是 | - | 存储文件路径；当前要求指向已初始化的非零大小文件 |
| `claim_code_rw` | string | 是 | 自动生成 | 读写权限领取码，用于客户端认证 |
| `claim_code_ro` | string | 否 | - | 只读权限领取码，启用只读导出 |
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

### Whole 模式（单机部署）

```bash
# 启动存储服务
./storer

# 首次运行会提示输入配置：
# role [whole]: (回车使用默认值)
# storage_file_path [data/disk.img]: (回车或输入路径)
# whole.listen_addr [127.0.0.1:9736]: (回车或输入地址)
# enable_read_only_export [n]: (y/n 选择是否启用只读)
```

注意：

- 当前 `storer` 启动时会校验 backend 文件大小必须大于 `0`
- 如果路径对应的是新建空文件，运行时会直接报错退出；应先准备好实际镜像文件

### Gateway + Storer 模式（分布式部署）

**1. 启动 Gateway**

```bash
./gateway

# 首次运行会提示输入配置：
# client.listen_addr [127.0.0.1:9736]: 0.0.0.0:9736
# storer.listen_addr [127.0.0.1:9836]: (回车)
# 输出: generated gateway_token = xxx...
```

**2. 启动 Storer**

```bash
./storer

# 首次运行会提示输入配置：
# role [whole]: storer
# storage_file_path [data/disk.img]: (回车或输入路径)
# storer.gateway_addr [127.0.0.1:9836]: (输入 Gateway 地址)
# storer.gateway_token: (输入 Gateway 生成的令牌)
```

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
│   │   └── frame.go         # 帧读写
│   │
│   └── storage/             # 存储后端
│       └── file.go          # 文件存储实现
│
├── go.mod
└── go.sum
```

## 技术要点

### 协议设计

- **帧格式**：24 字节定长头部 + 变长负载
- **操作码**：认证（0x01-0x02）、会话（0x03-0x06）、IO（0x10-0x12）、注册（0x20-0x21）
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
