# YumeDisk Server

YumeDisk 服务端负责网络磁盘的存储和转发，由 `gateway` 和 `storer` 两个程序组成。

## 组成

| 程序 | 作用 |
| --- | --- |
| `gateway` | 公网入口，接受客户端连接，按盘把会话转发到对应 storer |
| `storer` | 承载实际磁盘数据，支持 `whole` 单机模式和 `storer` 分布式模式 |

`whole` 模式只启动 `storer`，由它直接接受客户端连接；分布式模式先启动 `gateway`，再由
`storer` 主动注册到 gateway。

## 启动顺序与失败行为

- `storer` 先准备后端，再创建 `Core`、导出、会话和网络服务。后端准备解析配置与格式，检查平台、
  架构和地址宽度，打开并校验现有文件或插件，分配并持有内存、映射、文件和插件模块；任一步失败
  都在监听或注册前返回错误并释放本次取得的资源。`whole` 与 `storer` 两种角色共用这条路径。
- 准备结果只交付一种访问方式：RAM 或成功映射的内置 RAW 交付有界内存区域；禁用/不支持/失败
  回退的普通 RAW 文件交付复用已打开文件的 ByteIO；插件交付实例嵌入的 ByteIO，容量按逻辑盘，
  不映射宿主镜像文件。访问方式、容量和权限只有一个持有者，网络侧不重新打开文件、扫描插件或
  选择映射。
- 网络启动中途失败会撤销已启动的监听或链路并释放后端；正常退出先停止接收新请求、结束会话与
  在途访问、停止后台通知任务，再同步映射/文件和插件 ByteIO，最后按序解映射、关闭文件、关闭
  插件实例并释放模块。同步、解映射和关闭错误会通过退出日志或返回错误暴露，重复关闭不会重复释放。
- 普通拨号失败和已建立链路断开仍按 `5s` 间隔重连；TLS/Hello 失败、注册响应超时或注册被拒绝
  属于致命启动失败，会结束 storer 进程。`gateway` 任一 listener 启动失败会关闭已打开的另一
  listener 后返回错误。

## 后端访问接口与边界

- `backend.Prepare` / `PrepareWithOptions` 只接受配置和内部选项，返回 `Prepared`；`NewPrepared`
  是会校验单来源 `storage.Access` 的注入边界。`Prepared.Access` 只能有 `Region []byte` 或
  `byteio.ByteIO` 之一，容量与 `Size` 一致，权限在 `ReadOnly` 中唯一记录；`Prepared` 独占同步
  与释放回调，`Close` 只执行一次，先 `Sync` 再 `closeFn`，同步失败仍继续解映射/关闭/释放模块
  并合并返回错误。
- `storage.Store` 只借用 `Prepared.Access`：读写前检查范围和只读，读写门控允许并行读、写与关闭
  互斥，`Close` 等正在进行的访问返回后拒绝新访问。内存 Region 的 `Flush` 不落盘并返回成功；
  普通文件 ByteIO 的 `Flush` 同步文件并映射 `IO_ERROR`；插件 ByteIO 的状态在边界映射
  `ErrOutOfRange`（`INVALID_ARGUMENT`/`OUT_OF_RANGE`）、`ErrReadOnly`、`ErrIOFailed`（其余）。
- 网络侧退出顺序固定为停止接收与结束会话/在途访问 → 停止写后通知任务 → `Store.Close` →
  `Prepared.Close`；不能中断的插件回调返回前不会提前解映射、关闭文件或卸载模块。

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

`windows/amd64`、`linux/amd64`、`linux/arm64` 构建时，Makefile 会从
`PLUGIN_DIR`（默认 `../mkfs/build-verify/Release`，可用 `make PLUGIN_DIR=...` 覆盖）把
`yumedisk-img.vdi`、`yumedisk-img.vmdk`、`yumedisk-img.qcow2` 复制到 `storer/` 同目录；
目录不存在或缺少某个插件时跳过。`raw` 是 `storer` 内置能力，`auto` 是保留格式名，两者
都不会被复制或打包。`linux/arm` 和 `linux/arm_hf` 仅支持内置 `raw` 与内存盘，不复制插件。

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

不指定 `-c` 时仍按可执行文件所在目录查找。配置文件已存在时直接加载；不存在时生成模板，打印
令牌或领取码后退出；已存在的配置无效时直接报错，不会改写文件。编辑配置文件后再次启动才会校验配置并进入
监听或拨号。`storage_file_path` 与 `ram_size` 互斥且必须恰好配置一个：文件后端要求镜像已存在、
已初始化且大小非零，启动时不会自动创建文件或父目录，缺失时直接失败；内存盘不落盘。
`storage_file_format` 仅在文件后端生效，省略、空值或 `AUTO`（大小写不敏感）表示按扩展名
自动选择格式，显式格式名按 `[a-z0-9][a-z0-9_-]*`（ASCII 小写，最长 64）规范化并忽略
文件扩展名；`ram_size` 模式忽略该字段。TLS 证书、私钥和 CA 路径中的相对路径按配置文件
所在目录解析；`storage_file_path` 按进程工作目录解析。

## Whole 模式

适合单机部署和本地测试。

```toml
role = "whole"
storage_file_path = "disk.img"     # 或 storage_file_path = "" + ram_size = 1024
storage_file_format = "AUTO"       # AUTO/省略按扩展名选择；raw 为内置格式
```

```bash
./storer
```

默认监听 `127.0.0.1:9736`，直接对客户端提供标准 client-gateway 协议，不连接 gateway，也不要求
`[storer]` 配置项。`whole.tls_cert_file_path` 与 `whole.tls_key_file_path` 成对配置时启用 TLS，
否则使用明文 TCP。文件后端要求镜像大小大于 `0`；内存后端不落盘，进程退出后内容丢失。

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

3. 再次启动 `./storer`，它会注册到 `[storer].gateway_addr`。`role=storer` 为 `rw` 导出一条链接，
   配置了 `claim_code_ro` 时再为 `ro` 导出建立一条链接。拨号失败或链路断开后每 `5s` 重连一次；
   TLS/Hello 失败、注册响应超时或注册被拒绝会终止整个 storer 进程。

## 领取码

领取码用于客户端认证和磁盘身份识别：

- 前 16 个字符是磁盘 ID，后面是认证密钥；
- 总长度至少 80 个字符；
- 首次运行时自动生成，也可以手动指定；
- `claim_code_rw` 是读写权限，`claim_code_ro` 是只读权限，两者必须对应不同的磁盘 ID；
- `claim_code_ro` 留空或删除整行即关闭只读导出。

## 配置参考

### Gateway

```toml
[client]
listen_addr = "127.0.0.1:9736"
tls_cert_file_path = ""
tls_key_file_path = ""

[storer]
listen_addr = "127.0.0.1:9836"
gateway_token = "..."
tls_cert_file_path = ""
tls_key_file_path = ""
tls_ca_file_paths = []
```

- `client.listen_addr`：客户端监听地址，默认 `127.0.0.1:9736`。
- `client.tls_*`：成对配置时启用客户端侧 TLS；不支持 `client.tls_ca_file_paths`，配置后加载失败。
- `storer.listen_addr`：Storer 注册监听地址，默认 `127.0.0.1:9836`。
- `storer.gateway_token`：Storer 注册令牌，必须非空。
- `storer.tls_*`：证书和私钥成对配置时启用 Storer 侧 TLS；`tls_ca_file_paths` 为空时使用单向
  TLS，非空时用这些 CA 验证 storer 客户端证书并启用 mTLS，此时证书和私钥也必须配置。

### Storer

```toml
role = "storer"                    # whole 或 storer
storage_file_path = ""             # 与 ram_size 互斥，必须恰好配置一个
storage_file_format = "AUTO"       # 文件盘格式；AUTO/空值表示自动选择，raw 为内置格式
storage_mmap = true                # 文件盘使用内存映射；false 时用普通文件读写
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

- `role`：`whole` 或 `storer`；只用于 storer 程序。
- `storage_file_path` / `ram_size`：互斥且必须恰好配置一个；`ram_size` 单位为 MB，内存盘不落盘。
  文件盘只打开已存在的普通文件（写模式 `O_RDWR`，不创建文件或目录）；文件或父目录不存在时
  启动失败，不会留下空文件。
- `storage_file_format`：仅文件盘生效，默认 `AUTO`。省略、空值或 `AUTO`（大小写不敏感）时，
  `.img`、`.raw` 或无后缀（包括最后点后为空）使用内置 `raw`，其他后缀按可执行文件同目录下
  `yumedisk-img.<format>.dll/.so` 插件声明的扩展名匹配，不探测文件内容；插件目录固定为可执行
  文件同目录，不搜索 CWD 或 PATH。显式格式名按 ASCII 小写规范化为
  `[a-z0-9][a-z0-9_-]*`（最长 64），`raw` 使用内置 raw，其他格式只加载
  `yumedisk-img.<format>` 插件并忽略路径扩展名。`auto` 是保留格式名，任意大小写的
  `yumedisk-img.auto` 和 `yumedisk-img.raw` 插件文件都会被跳过，不会注册扩展名。插件缺失、
  校验失败、扩展名无匹配或文件不存在都会在启动阶段失败。插件平台支持 `linux/amd64`、
  `linux/arm64`、`windows/amd64`；`linux/arm`/`linux/arm_hf` 只支持内置 `raw` 与内存盘，
  非 `raw` 文件盘启动会明确报不支持。
- `storage_mmap`：文件盘是否尝试内存映射，默认 `true`；设为 `false` 时用普通文件 ByteIO 读写。
  仅 64 位 Linux/Windows 支持映射；映射成功时把整文件共享映射作为有界内存区域交付，其他平台、
  禁用或映射失败时回退到复用同一已打开文件的普通文件 ByteIO。内存盘不分配文件映射并忽略该
  开关。插件格式始终直接使用实例嵌入的 ByteIO（`read_at` / `write_at` / `fill_range` /
  `flush`），不把宿主镜像文件映射为逻辑盘，即使 `storage_mmap = true`。镜像大小在打开时确定，
  运行期间不能被其它进程截断。释放映射前同步映射并同步文件句柄，任一步失败都会报告且仍继续
  解映射和关闭。启动日志输出实际 `format`、`path`、`access`、`source`、`plugin`、`size_bytes`、
  `read_only`、`mmap_configured` 和 `mmap_actual`；回退时另记录失败原因。
- `claim_code_rw` / `claim_code_ro`：客户端领取码；`claim_code_ro` 留空或删除整行关闭只读导出。
  `rw` 与 `ro` 导出共享同一个后端和存储访问；写入权限由导出元数据限制，后端准备失败不会启动
  导出、会话或通知任务。
- `whole.listen_addr`：whole 模式监听地址，默认 `127.0.0.1:9736`。
- `whole.tls_*`：证书和私钥成对配置时在 whole 的 client-facing 监听口启用 TLS；不支持
  `whole.tls_ca_file_paths`，配置后加载失败。
- `storer.gateway_addr` / `gateway_token`：storer 模式连接 gateway 的地址（默认 `127.0.0.1:9836`）
  和令牌，令牌在 `role=storer` 时不能为空。
- `storer.tls_enabled`：默认 `false`，是 dial 端唯一 TLS 开关；开启后用系统 CA 池加
  `tls_ca_file_paths` 验证 gateway（ServerName 取 `gateway_addr` 的 host），可同时提供
  `tls_cert_file_path` / `tls_key_file_path` 作为客户端证书；关闭时不加载 cert/key/CA。
- `network.compression_enabled`：默认 `true`，作用于 `whole` 和 `role=storer` 的 compact 版本
  协商。关闭时服务端只提供 raw 版本 `0`；全同字节载荷仍使用固定的 solid-byte 编码。

## License

MIT License
