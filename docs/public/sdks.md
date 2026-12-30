# 开发包（SDK）

本文档说明仓库产出的两套自包含开发包：`AppKernel SDK`（Windows x64）与
`img SDK`（Windows x64、Linux amd64、Linux arm64）。

- `AppKernel SDK` 直接对接驱动与 `AppKernel`，版本使用组件版本，从
  [`windows/shared/yumedisk_proto.h`](../../windows/shared/yumedisk_proto.h) 的
  `YUMEDISK_COMPONENT_VERSION_BE` 解析（当前 `0.1.2.3`）；包文件名、`manifest.json` 的
  `package_version` / `component_version` 均使用该值。
- `img SDK` 不直接接触驱动和 `AppKernel`，版本跟随客户端发布版本，从
  `windows/tauri-client/src/entities/appInfo/model.ts` 的 `CLIENT_VERSION` 解析（当前
  `alpha6.5`，后续例如 `alpha6.6`、`beta` 或正式版本）；包文件名与 `manifest.json` 的
  `package_version` 使用该值，`manifest.json` 不携带 `versionbe` / `component_version`。

两个 SDK 的版本来源都只有一处，打包工具不维护第二份版本号。

## 产物清单

打包工具输出到仓库根 `dist/sdk/`（`/dist/` 已被根 `.gitignore` 忽略，二进制产物不提交）：

| SDK | 目标平台 | 包文件名 | 版本来源 | 构建工具 |
| --- | --- | --- | --- | --- |
| AppKernel SDK | Windows x64 | `yumedisk-ak-sdk-<versionbe>-windows-x64.zip` | 组件版本（当前 `0.1.2.3`） | MSVC + MinGW 产物 |
| img SDK | Windows x64 | `yumedisk-img-sdk-<客户端版本>-windows-x64.zip` | 客户端版本（当前 `alpha6.5`） | MinGW `mkfs/build-verify` 产物 |
| img SDK | Linux amd64 | `yumedisk-img-sdk-<客户端版本>-linux-amd64.tar.gz` | 客户端版本（当前 `alpha6.5`） | 外部提供的 Linux amd64 宿主产物 |
| img SDK | Linux arm64 | `yumedisk-img-sdk-<客户端版本>-linux-arm64.tar.gz` | 客户端版本（当前 `alpha6.5`） | 外部提供的 Linux arm64 宿主产物（可交叉编译） |

每个包根目录都包含 `LICENSE`、`manifest.json` 和 `SHA256SUMS`：

- `manifest.json`：记录 `sdk`、`package_version`、`abi`、`platform`、`arch`、`archive`、
  包内文件列表与各自 SHA-256；AppKernel 包额外记录 `component_version`（与
  `package_version` 同为组件版本），img 包不记录 `component_version`，额外记录
  `img_plugin_abi_version`（值为公开头文件中的 `IMG_PLUGIN_ABI_VERSION`，当前 `2`）。
- `SHA256SUMS`：`<sha256>  <path>` 格式，覆盖包内除自身外的全部文件（含 `manifest.json`），
  可在解压目录用 `sha256sum -c SHA256SUMS` 校验。

包内不包含仓库绝对路径、`.git`、`target/`、`build-*`、测试二进制或临时文件；文档中的
相对链接均指向包内实际文件。

## AppKernel SDK

包结构：

```text
include/appkernel.h
include/yumedisk_proto.h
lib/msvc/x64/AppKernel.lib
lib/mingw/x64/libAppKernel.dll.a
bin/x64/AppKernel.dll
cmake/YumeDiskAppKernelConfig.cmake
examples/minimal/{main.c,CMakeLists.txt,README.md}
docs/AppKernel-SDK文档.md
README.md
LICENSE
manifest.json
SHA256SUMS
```

使用方式：

- CMake 工程 `find_package(YumeDiskAppKernel CONFIG REQUIRED)` 后链接
  `YumeDisk::AppKernel`；配置按编译器选择 MSVC `.lib` 或 MinGW `.dll.a`，并附带
  `include/` 与 `bin/x64/AppKernel.dll` 路径（变量 `YumeDiskAppKernel_INCLUDE_DIRS`、
  `YumeDiskAppKernel_RUNTIME_DLL`）。
- 示例 `examples/minimal` 只包含 `<appkernel.h>` 并调用 `AkQueryComponentVersions`，
  可在包外目录用 MinGW 和 MSVC 编译；运行时把 `bin/x64/AppKernel.dll` 放到可执行文件
  同目录或 `PATH` 中。
- `bin/x64/AppKernel.dll` 为与当前源码同源的 MinGW x64 构建；MSVC 与 MinGW 导入库分别
  来自对应编译器对同一份源码的构建，两者导出符号一致并链接到该 DLL。`manifest.json`
  的 `build` 字段记录两份 DLL 与导入库的 SHA-256 来源。
- 版本与 ABI：`AK_VERSION_BE == YUMEDISK_COMPONENT_VERSION_BE`，C ABI 固定为
  `__cdecl`，句柄为 32 位不透明 id；当前仅 Windows x64。

完整接口与宿主接入说明见包内 `docs/AppKernel-SDK文档.md`。

## img SDK

包结构（`<platform>` 为 `windows-x64`、`linux-amd64` 或 `linux-arm64`）：

```text
include/img/{img_status.h,img_io.h,img_plugin.h}
cmake/YumeDiskImgPlugin.cmake
examples/minimal-plugin/{minimal_plugin.c,CMakeLists.txt,README.md}
host/<platform>/yumedisk-mkfs(.exe)
host/<platform>/yumedisk-img.raw.(dll|so)
docs/img-sdk.md
README.md
LICENSE
manifest.json
SHA256SUMS
```

- 公开头文件与 [img-sdk](./img-sdk.md) 一致；插件只依赖 `include/img/` 和 C11 编译器，
  不链接 `mkfs` 内部库。
- `cmake/YumeDiskImgPlugin.cmake` 提供 `add_yumedisk_img_plugin(<target> FORMAT <name>
  SOURCES ...)`：自动设置 C11、`C_VISIBILITY_PRESET hidden`、无 `lib` 前缀，并输出
  `yumedisk-img.<name>.dll` / `.so`，可选 `OUTPUT_DIR`、`INCLUDE_DIRS`、
  `LINK_LIBRARIES`。
- `examples/minimal-plugin` 实现一个 512 字节头 + 固定容量 flat 单文件格式（扩展名
  `.ydex`），覆盖 `OPEN_EXISTING` / `ALLOW_CREATE` / `MUST_CREATE` / `READ_ONLY` /
  `SAFE_REPAIR`（干净镜像 no-op）、读、写、填充、刷盘、关闭、`open_result` 状态填写，
  `resize` 返回 `UNSUPPORTED`。
- 宿主 `host/<platform>/yumedisk-mkfs` 只从自身目录加载 `yumedisk-img.<format>.<ext>`；
  随包带内置 `raw` 插件。把示例插件产物复制到宿主目录后可执行：

```bash
yumedisk-mkfs --list
yumedisk-mkfs --format example --file-system fat16 --path disk.ydex --new 16
yumedisk-mkfs --format example --file-system fat16 --path disk.ydex --yes
```

- Linux 包（`.tar.gz`）中宿主可执行文件与 `.so` 权限为 `0755`；Windows 包为 `.zip`。
- 版本与 ABI：SDK 版本为客户端版本 `CLIENT_VERSION`（当前 `alpha6.5`），不携带
  `YUMEDISK_COMPONENT_VERSION_BE`；插件 `IMG_PLUGIN_ABI_VERSION` 当前为 `2`，加载器
  校验入口符号、`abi_version`、`struct_size` 和扩展名声明。`open` 接收必填
  `img_open_result*`，按 `struct_size` 与 `image_state` 返回本次打开状态；ABI 1 插件
  由加载器直接报版本不匹配。

## 生成开发包

工具位于 `tools/sdk/`（Go，仅使用标准库）：

```bash
go run -C tools/sdk . \
  --linux-amd64-host-dir <包含 Linux amd64 yumedisk-mkfs 与 yumedisk-img.raw.so 的目录> \
  --linux-arm64-host-dir <包含 Linux arm64 yumedisk-mkfs 与 yumedisk-img.raw.so 的目录>
```

可只生成部分目标：

```bash
go run -C tools/sdk . --targets ak
go run -C tools/sdk . --targets img-windows
go run -C tools/sdk . --targets img-linux-amd64 --linux-amd64-host-dir <目录>
go run -C tools/sdk . --targets img-linux-arm64 --linux-arm64-host-dir <目录>
```

工具在打包前检查构建产物存在且不早于对应源码输入：

- AppKernel：`windows/AppKernel/build-vs2026/Release/{AppKernel.dll,AppKernel.lib}` 与
  `windows/AppKernel/build/{AppKernel.dll,libAppKernel.dll.a}`。
- img Windows：`mkfs/build-verify/Release/{yumedisk-mkfs.exe,yumedisk-img.raw.dll}`。
- img Linux amd64 / arm64：分别由 `--linux-amd64-host-dir`、`--linux-arm64-host-dir`
  （或环境变量 `YUMEDISK_LINUX_AMD64_HOST_DIR`、`YUMEDISK_LINUX_ARM64_HOST_DIR`）提供
  `yumedisk-mkfs` 与 `yumedisk-img.raw.so`，并校验 ELF 64 位小端及机器类型
  （x86-64 / AArch64）。

Linux arm64 宿主可用 `aarch64-linux-gnu-gcc` 交叉编译，具体命令见
[`tools/sdk/README.md`](../../tools/sdk/README.md)。

详细参数、模板目录和检查规则见 [`tools/sdk/README.md`](../../tools/sdk/README.md)。
