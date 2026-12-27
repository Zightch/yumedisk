# tools/sdk

`AppKernel SDK` 与 `img SDK` 的构建/打包工具（Go，纯标准库，跨平台）。输出统一写到
仓库根 `dist/sdk/`（根 `.gitignore` 已忽略 `/dist/`，二进制产物不提交）。

## 用法

需要 Go 1.22+。在仓库根执行：

```bash
go run -C tools/sdk . \
  --linux-amd64-host-dir <Linux amd64 宿主产物目录> \
  --linux-arm64-host-dir <Linux arm64 宿主产物目录>
```

每个 Linux 宿主目录需包含 `yumedisk-mkfs` 与 `yumedisk-img.raw.so`，且架构与目标一致。
也可通过环境变量 `YUMEDISK_LINUX_AMD64_HOST_DIR`、`YUMEDISK_LINUX_ARM64_HOST_DIR`
指定。

常用参数：

| 参数 | 说明 |
| --- | --- |
| `-targets ak,img-windows,img-linux-amd64,img-linux-arm64` | 要生成的包，默认全部 |
| `-out <dir>` | 输出目录，默认 `<repo>/dist/sdk` |
| `-linux-amd64-host-dir <dir>` | Linux amd64 img 宿主产物目录 |
| `-linux-arm64-host-dir <dir>` | Linux arm64 img 宿主产物目录 |
| `-linux-host-dir <dir>` | 兼容旧用法，等价于 `-linux-amd64-host-dir` |
| `-repo <dir>` | 仓库根，默认从当前目录向上查找 |

示例：

```bash
# 只生成 AppKernel SDK
go run -C tools/sdk . --targets ak

# 只生成两个 Linux img SDK
go run -C tools/sdk . --targets img-linux-amd64,img-linux-arm64 \
  --linux-amd64-host-dir /path/to/linux-amd64-host \
  --linux-arm64-host-dir /path/to/linux-arm64-host
```

## 版本来源

- AppKernel SDK 使用组件版本：从 `windows/shared/yumedisk_proto.h` 的
  `YUMEDISK_COMPONENT_VERSION_BE`（`YUMEDISK_VERSION_BE(a,b,c,d)`）解析，不维护第二份。
  包文件名与 `manifest.json` 的 `package_version` / `component_version` 均使用该值。
- img SDK 版本跟随客户端版本：从
  `windows/tauri-client/src/entities/appInfo/model.ts` 的 `CLIENT_VERSION` 解析（例如
  `alpha6.5`，后续为 `alpha6.6`、`beta` 或正式版本字符串），不使用、也不携带
  `YUMEDISK_COMPONENT_VERSION_BE`。包文件名与 `manifest.json` 的 `package_version`
  使用该值，`manifest.json` 不写 `component_version`。
- img 插件 ABI 版本从 `mkfs/include/img/img_plugin.h` 的 `IMG_PLUGIN_ABI_VERSION` 解析。

## 构建产物前置要求

工具不会自动编译，但会检查每个产物存在、是目标架构（PE x64 / ELF x86-64 /
ELF AArch64 / 导入库），且修改时间不早于对应源码输入；过期时报错并给出重建提示。
先确保：

```bash
# AppKernel MinGW（windows/AppKernel/build）
cmake --build windows/AppKernel/build

# AppKernel MSVC（windows/AppKernel/build-vs2026，Visual Studio 生成器）
"<VS>/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe" \
  --build windows/AppKernel/build-vs2026 --target AppKernel --config Release

# img Windows 宿主（mkfs/build-verify）
cmake --build mkfs/build-verify
```

Linux img 宿主由外部目录提供，工具检查其为 ELF 64 位小端、机器类型为对应架构
（amd64 为 x86-64，arm64 为 AArch64）并记录到包中。Linux 宿主可在目标机/同架构机原生
构建，或用交叉工具链构建；例如在 x86-64 Linux 上用 `aarch64-linux-gnu-gcc`：

```bash
cmake -S mkfs -B mkfs/build-arm64 \
  -DCMAKE_SYSTEM_NAME=Linux \
  -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
  -DCMAKE_C_COMPILER=aarch64-linux-gnu-gcc \
  -DCMAKE_BUILD_TYPE=Release \
  -DMKFS_BUILD_TESTS=OFF \
  -DCMAKE_LIBRARY_PATH=/usr/aarch64-linux-gnu/lib
cmake --build mkfs/build-arm64
# 产物位于 mkfs/build-arm64/Release/，作为 --linux-arm64-host-dir 使用
```

`CMAKE_LIBRARY_PATH` 用于避免 Debian/CMake 3.18 交叉编译时 `FindIconv` 找不到
multiarch 的 `libc.so`。

## 输出与检查

每个包包含：

- `manifest.json`：`sdk`、`display_name`、`package_version`、`abi`、`platform`、
  `arch`、`archive`、`build`、`files`（路径/大小/SHA-256）；AppKernel 包额外带
  `component_version`，img 包不带该字段并额外带 `img_plugin_abi_version`（顶层与
  `abi` 内各一份）。
- `SHA256SUMS`：`<sha256>  <path>`，覆盖包内除自身外全部文件（含 `manifest.json`）。
- 包内文档的断链检查：Markdown 相对链接必须指向包内实际文件。
- 禁止项检查：仓库绝对路径、`.git`、`target/`、`build-*` 路径段。
- 归档确定性：固定条目时间与权限；Linux 包中宿主可执行文件与 `.so` 权限为 `0755`。

工具会把失败原因打印到 stderr 并以非零状态退出；成功时逐文件打印哈希与大小。

## 模板

`tools/sdk/templates/` 保存包内自包含文件，构建时按变量（版本、平台、宿主目录等）
渲染并写入归档：

```text
templates/
  appkernel/
    README.md
    cmake/YumeDiskAppKernelConfig.cmake
    examples/minimal/{main.c,CMakeLists.txt,README.md}
  img/
    README.md
    cmake/YumeDiskImgPlugin.cmake
    examples/minimal-plugin/{minimal_plugin.c,CMakeLists.txt,README.md}
    docs-tail.md
```

`AppKernel-SDK文档.md` 从 `windows/AppKernel/` 复制，`docs/img-sdk.md` 从
`docs/public/img-sdk.md` 复制并替换包内路径与末尾章节；`LICENSE` 从仓库根复制。
