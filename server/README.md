# YumeDisk Server

YumeDisk 服务端负责网络磁盘的存储和转发，由 `gateway` 和 `storer` 两个程序组成。

## 组成

| 程序 | 作用 |
| --- | --- |
| `gateway` | 公网入口，接受客户端连接，按盘把会话转发到对应 storer |
| `storer` | 承载实际磁盘数据，支持 `whole` 单机模式和 `storer` 分布式模式 |

`whole` 模式只启动 `storer`，由它直接接受客户端连接；分布式模式先启动 `gateway`，再由
`storer` 主动注册到 gateway。

## 构建与打包

需要 Go 1.25.1 或更新版本。Makefile 在 Windows 的 `cmd`、PowerShell 5 和 PowerShell 7 下
都使用同一套 cmd 配方；Linux 下使用 `sh`。在 `server/` 目录执行：

```bash
make                                  # 只生成当前平台/架构的目录和二进制
make PACKAGE=1                        # 生成目录并压缩为 zip/tar.gz
make package                          # 同 PACKAGE=1
make all                              # 生成所有支持平台/架构的目录和二进制
make all PACKAGE=1                    # 所有平台/架构，生成目录并压缩
make all package                      # 同 PACKAGE=1
make PLATFORM=linux ARCH=amd64        # 指定平台/架构
make PLATFORM=linux ARCH=arm64
make PLATFORM=linux ARCH=arm_hf       # GOARCH=arm, GOARM=7
make PLATFORM=linux ARCH=arm          # GOARCH=arm, GOARM=5
make PLATFORM=windows ARCH=amd64
```

`PLATFORM` 和 `ARCH` 都不指定时使用当前系统；当前系统是 arm 时按 `GOARM=7` 映射到
`arm_hf`。不支持的组合会直接报错。`make all` 不看当前系统，按 `windows/amd64`、
`linux/amd64`、`linux/arm64`、`linux/arm_hf`、`linux/arm` 依次构建全部目标；不带
`PACKAGE=1`（或 `package`）时只生成暂存目录，不生成压缩包。

不带 `PACKAGE=1` 时只生成暂存目录：

```text
out/<platform>-<arch>/
  gateway/
    gateway(.exe)
  storer/
    storer(.exe)
```

带 `PACKAGE=1` 时额外生成：

```text
out/yumedisk-server-<platform>-<arch>.zip       # Windows
out/yumedisk-server-<platform>-<arch>.tar.gz    # Linux
```

压缩包根目录固定为 `gateway/` 和 `storer/`；Linux 包条目权限为 `0755`，解压后可以直接执行。

## 首次运行

`gateway` 和 `storer` 第一次启动都会在可执行文件所在目录生成 `config.toml`，打印令牌或
领取码后退出：

```bash
./storer
# claim_code_rw = ...
# claim_code_ro = ...
# 配置文件已就绪，你可以先对其进行配置，程序退出
```

用 `-c <路径>` 可以改用指定位置的配置文件；文件不存在时同样会在该路径生成模板：

```bash
./storer -c /etc/yumedisk/storer.toml
./gateway -c /etc/yumedisk/gateway.toml
```

不指定 `-c` 时仍按可执行文件所在目录查找。编辑配置文件后再次启动才会校验配置并进入
监听或拨号。`storage_file_path` 必须指向已经初始化的非零大小镜像；也可以改用 `ram_size`
使用内存盘。配置里的相对路径按配置文件所在目录解析。

## Whole 模式

适合单机部署和本地测试。

```toml
role = "whole"
storage_file_path = "disk.img"     # 或 storage_file_path = "" + ram_size = 1024
```

```bash
./storer
```

默认监听 `127.0.0.1:9736`。文件后端要求镜像大小大于 `0`；内存后端不落盘，进程退出后内容丢失。

## Gateway + Storer 模式

适合公网 gateway + 内网 storer。

1. 启动 `gateway`：

   ```bash
   ./gateway
   ```

   首次运行生成 `config.toml` 并打印 `gateway_token`，编辑后再次启动。

2. 启动 `storer`：

   ```bash
   ./storer
   ```

   首次运行生成 `config.toml` 和领取码，编辑：

   - `role = "storer"`；
   - 配置 `storage_file_path` 或 `ram_size`；
   - 把 gateway 配置里的 `storer.gateway_token` 填到当前文件的 `[storer].gateway_token`；
   - 需要 TLS 时再填写证书和 CA。

3. 再次启动 `./storer`，它会注册到 `[storer].gateway_addr`。

## 领取码

领取码用于客户端认证和磁盘身份识别：

- 前 16 个字符是磁盘 ID，后面是认证密钥；
- 总长度至少 80 个字符；
- 首次运行时自动生成，也可以手动指定；
- `claim_code_rw` 是读写权限，`claim_code_ro` 是只读权限，两者必须对应不同的磁盘 ID；
- 删除 `claim_code_ro` 整行即关闭只读导出。

## 配置参考

### Gateway

```toml
[client]
listen_addr = "0.0.0.0:9736"
tls_cert_file_path = "certs/client.crt"
tls_key_file_path = "certs/client.key"

[storer]
listen_addr = "127.0.0.1:9836"
gateway_token = "..."
tls_cert_file_path = "certs/storer.crt"
tls_key_file_path = "certs/storer.key"
tls_ca_file_paths = []
```

- `client.listen_addr`：客户端监听地址，默认 `127.0.0.1:9736`。
- `client.tls_*`：成对配置时启用客户端侧 TLS。
- `storer.listen_addr`：Storer 注册监听地址，默认 `127.0.0.1:9836`。
- `storer.gateway_token`：Storer 注册令牌。
- `storer.tls_*`：成对配置时启用 Storer 侧 TLS；`tls_ca_file_paths` 非空时启用 mTLS。

### Storer

```toml
role = "storer"                    # whole 或 storer
storage_file_path = ""             # 与 ram_size 二选一
# ram_size = 1024                  # 内存盘大小，单位 MB
claim_code_rw = "..."
claim_code_ro = "..."

[whole]
listen_addr = "127.0.0.1:9736"
tls_cert_file_path = ""
tls_key_file_path = ""

[storer]
gateway_addr = "127.0.0.1:9836"
gateway_token = ""
tls_enabled = false
tls_cert_file_path = ""
tls_key_file_path = ""
tls_ca_file_paths = []

[network]
compression_enabled = true
```

- `role`：`whole` 或 `storer`。
- `storage_file_path` / `ram_size`：二选一；内存盘不落盘。
- `claim_code_rw` / `claim_code_ro`：客户端领取码。
- `whole.listen_addr`：whole 模式监听地址。
- `storer.gateway_addr` / `gateway_token`：storer 模式连接 gateway 的地址和令牌。
- `storer.tls_enabled`：是否在 TCP 后建立 TLS。
- `network.compression_enabled`：是否启用数据压缩。

## License

MIT License
