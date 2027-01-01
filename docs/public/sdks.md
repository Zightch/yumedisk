# 开发包（SDK）

本文档说明仓库产出的三套自包含开发包：`AppKernel SDK`（Windows x64）、`img SDK`（Windows x64、Linux amd64、Linux arm64）与 `ByteIO SDK`（跨平台源码包）。

- `AppKernel SDK` 直接对接驱动与 `AppKernel`，版本使用组件版本，从
  [`windows/shared/yumedisk_proto.h`](../../windows/shared/yumedisk_proto.h) 的
  `YUMEDISK_COMPONENT_VERSION_BE` 解析（当前 `0.1.2.3`）；包文件名、`manifest.json` 的
  `package_version` / `component_version` 均使用该值。
- `img SDK` 不直接接触驱动和 `AppKernel`，版本跟随客户端发布版本，从
  `windows/tauri-client/src/entities/appInfo/model.ts` 的 `CLIENT_VERSION` 解析（当前
  `alpha6.5`，后续例如 `alpha6.6`、`beta` 或正式版本）；包文件名与 `manifest.json` 的
  `package_version` 使用该值，`manifest.json` 不携带 `versionbe` / `component_version`。
- `ByteIO SDK` 是 ByteIO 标准、C 公共头、Rust/Go 绑定与跨语言示例的独立源码包，也不直接接触
  驱动和 `AppKernel`，包版本跟随客户端版本 `CLIENT_VERSION`（当前 `alpha6.5`），
  `manifest.json` 记录 `package_version` 但不记录 `component_version`；ByteIO ABI
  从 [`byteio/include/byteio.h`](../../byteio/include/byteio.h) 的 `BYTEIO_ABI_VERSION`
  解析（当前 `1`），写入 `abi` 与顶层 `byteio_abi_version`。

三套 SDK 的版本和 ABI 来源都只有仓库中的权威文件，打包工具不维护第二份版本号；没有明确要求时不修改客户端或组件版本。

## 产物清单

打包工具输出到仓库根 `dist/sdk/`（`/dist/` 已被根 `.gitignore` 忽略，二进制产物不提交）：

| SDK | 目标平台 | 包文件名 | 版本来源 | 构建工具 |
| --- | --- | --- | --- | --- |
| AppKernel SDK | Windows x64 | `yumedisk-ak-sdk-<versionbe>-windows-x64.zip` | 组件版本（当前 `0.1.2.3`） | MSVC + MinGW 产物 |
| img SDK | Windows x64 | `yumedisk-img-sdk-<客户端版本>-windows-x64.zip` | 客户端版本（当前 `alpha6.5`） | MinGW-w64 + Ninja |
| img SDK | Linux amd64 | `yumedisk-img-sdk-<客户端版本>-linux-amd64.tar.gz` | 客户端版本（当前 `alpha6.5`） | 原生构建或导入 Linux amd64 宿主 |
| img SDK | Linux arm64 | `yumedisk-img-sdk-<客户端版本>-linux-arm64.tar.gz` | 客户端版本（当前 `alpha6.5`） | 原生、交叉构建或导入 Linux arm64 宿主 |
| ByteIO SDK | 源码包（`platform=any`、`arch=any`） | `yumedisk-byteio-sdk-<客户端版本>.zip` | 客户端版本（当前 `alpha6.5`）；ABI `BYTEIO_ABI_VERSION`（当前 `1`） | 规范、头、绑定与独立示例 |

每个包根目录都包含 `LICENSE`、`manifest.json` 和 `SHA256SUMS`：

- `manifest.json`：记录 `sdk`、`package_version`、`abi`、`platform`、`arch`、`archive`、
  包内文件列表与各自 SHA-256；AppKernel 包额外记录 `component_version`（与
  `package_version` 同为组件版本），img 包不记录 `component_version`，额外记录
  `img_plugin_abi_version`（当前 `2`）和 `byteio_abi_version`（当前 `1`）；
  ByteIO 包不记录 `component_version`，记录顶层 `byteio_abi_version` 与 `abi` 中的
  `kind=byteio`、`byteio_abi_version`、`descriptor_bits=64`、`layout_bytes=56`。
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
  用 MinGW 或 MSVC 编译时自动复制 DLL。查询失败返回 1，组件版本不匹配返回 2。
- `bin/x64/AppKernel.dll` 为与当前源码同源的 MinGW x64 构建；MSVC 与 MinGW 导入库分别
  来自对应编译器对同一份源码的构建，两者导出符号一致并链接到该 DLL。`manifest.json`
  的 `build` 字段记录两份 DLL 与导入库的 SHA-256 来源。
- 版本与 ABI：`AK_VERSION_BE == YUMEDISK_COMPONENT_VERSION_BE`，C ABI 固定为
  `__cdecl`，句柄为 32 位不透明 id；当前仅 Windows x64。公开宿主接入仍属于 App-owned：
  `AppKernel` 不直接消费 ByteIO，槽路径由 BackendRust 或自有宿主的 `AK_DISK_OPS` 实现。

完整接口与宿主接入说明见包内 `docs/AppKernel-SDK文档.md`，接入关系见 [架构总览](../overview/architecture.md)。

## img SDK

包结构（`<platform>` 为 `windows-x64`、`linux-amd64` 或 `linux-arm64`）：

```text
include/img/{img_status.h,img_instance.h,img_plugin.h,byteio.h}
cmake/YumeDiskImgPlugin.cmake
examples/minimal-plugin/{minimal_plugin.c,ydex.c,ydex.h,file.h,check.c,CMakeLists.txt,README.md}
docs/SPEC.md
host/<platform>/yumedisk-mkfs(.exe)
host/<platform>/yumedisk-img.raw.(dll|so)
docs/img-sdk.md
README.md
LICENSE
manifest.json
SHA256SUMS
```

- 公开头文件与 [img-sdk](./img-sdk.md) 一致；`include/img/byteio.h` 与根目录
  [`byteio/include/byteio.h`](../../byteio/include/byteio.h) 同源；插件只依赖 `include/img/` 和 C11 编译器，
  不链接 `mkfs` 内部库。
- `cmake/YumeDiskImgPlugin.cmake` 提供 `add_yumedisk_img_plugin(<target> FORMAT <name>
  SOURCES ...)`：自动设置 C11、`C_VISIBILITY_PRESET hidden`、无 `lib` 前缀，并输出
  `yumedisk-img.<name>.dll` / `.so`，可选 `OUTPUT_DIR`、`INCLUDE_DIRS`、
  `LINK_LIBRARIES`。
- `examples/minimal-plugin` 实现一个 512 字节头 + 固定容量 flat 单文件格式（扩展名
  `.ydex`），覆盖 `OPEN_EXISTING` / `ALLOW_CREATE` / `MUST_CREATE` / `READ_ONLY` /
  `SAFE_REPAIR`（干净镜像 no-op）、读、写、填充、刷盘、关闭、`open_result` 状态填写，
  `resize` 返回 `UNSUPPORTED`。CTest 加载编译后的插件，关闭后只读重开检查持久化与越界。
- 宿主 `host/<platform>/yumedisk-mkfs` 只从自身目录加载 `yumedisk-img.<format>.<ext>`；
  随包带内置 `raw` 插件。把示例插件产物复制到宿主目录后可执行：

```bash
yumedisk-mkfs --list
yumedisk-mkfs --format example --file-system fat16 --path disk.ydex --new 16
```

- Linux 包（`.tar.gz`）中宿主可执行文件与 `.so` 权限为 `0755`；Windows 包为 `.zip`。
- 版本与 ABI：SDK 版本为客户端版本 `CLIENT_VERSION`（当前 `alpha6.5`），不携带
  `YUMEDISK_COMPONENT_VERSION_BE`；插件 `IMG_PLUGIN_ABI_VERSION` 当前为 `2`，加载器
  校验入口符号、`abi_version`、`struct_size` 和扩展名声明。`open` 接收必填
  `img_open_result*`，按 `struct_size` 与 `image_state` 返回本次打开状态；`img_instance` 嵌入 `byteio` 标准描述符（64 位 88 字节，无外层容量副本），字节访问直接通过 `byteio_*`，旧 ABI 插件和早期同号开发二进制由当前源码重建后再加载。img ABI 1 已发布并冻结，下一发布版为 ABI 2。
- 宿主与插件通过动态加载入口工作；仅有 ByteIO 函数表不能推断 `img_open_request` 的路径、打开标志、容量、扇区大小或修复授权，这些参数由插件入口传入。

## ByteIO SDK

`SPEC.md` 和 `include/byteio.h` 定义字节操作与布局。`rust/` 是可直接用路径依赖的 crate，`go/` 提供 module `yumedisk/byteio`。在解压目录运行 `bash examples/run_matrix.sh`，`host.c` 依次加载 `memory.c`、`memory.rs`、`memory.go` 构建的库，运行 3×3 组合。独立回归程序留在仓库 `byteio/tests/`。参阅 [ByteIO SDK 与绑定](./byteio-sdk.md)。

## 生成开发包

```bash
go run -C tools/sdk . -targets byteio
# Windows x64
go run -C tools/sdk . -targets ak,img-windows
# Linux amd64 + arm64 交叉工具链
go run -C tools/sdk . -targets img-linux-amd64,img-linux-arm64
```

构建工具从源码生成所选目标的运行库、导入库和宿主，再校验文件与归档。Windows 汇总五包时可传入 Linux 两个架构的预构建宿主。参数、工具链与解压验收见[构建说明](../../tools/sdk/README.md)。
