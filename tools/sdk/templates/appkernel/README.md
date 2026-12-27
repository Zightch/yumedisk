# YumeDisk AppKernel SDK {{VERSION}}（Windows x64）

本包是 `AppKernel {{VERSION}}` 的独立开发包：包含公开 C 头文件、MSVC / MinGW 导入库、
运行所需 DLL、CMake 配置和最小 C 示例。宿主按 C ABI 调用 `AppKernel`，驱动版本与
`AppKernel` 版本由组件版本 `{{VERSION}}` 统一约束。

## 包内容

```text
include/appkernel.h                     AppKernel 公开 C 接口
include/yumedisk_proto.h                共享协议与组件版本定义
lib/msvc/x64/AppKernel.lib              MSVC x64 导入库
lib/mingw/x64/libAppKernel.dll.a        MinGW x64 导入库
bin/x64/AppKernel.dll                   运行时 DLL
cmake/YumeDiskAppKernelConfig.cmake     CMake 包配置（YumeDisk::AppKernel）
examples/minimal/                       最小 C 示例
docs/AppKernel-SDK文档.md               完整 SDK 文档（包内自包含）
manifest.json                           包元数据与文件哈希
SHA256SUMS                              包内文件校验和
```

`lib/msvc` 与 `lib/mingw` 分别来自对应编译器对当前源码的构建；`bin/x64/AppKernel.dll`
是与两份导入库导出符号一致的 x64 运行时 DLL。两个导入库都链接到
`bin/x64/AppKernel.dll`。

## 环境要求

- Windows x64
- MSVC（Visual Studio / Build Tools）或 MinGW-w64（GCC）
- 可选：CMake 3.18 及以上

宿主侧不要定义 `AK_BUILD_DLL`，该宏只用于构建 DLL 本身。

## 使用 CMake

在包根目录执行（按本机安装的生成器选择）：

MinGW：

```bash
cmake -S examples/minimal -B build-mingw -G "MinGW Makefiles"
cmake --build build-mingw
copy bin\x64\AppKernel.dll build-mingw\appkernel-minimal.exe 2>nul
build-mingw\appkernel-minimal.exe
```

MSVC（生成器名按已安装 Visual Studio 版本替换，例如 `Visual Studio 17 2022`）：

```bash
cmake -S examples/minimal -B build-msvc -G "Visual Studio 17 2022" -A x64
cmake --build build-msvc --config Release
copy bin\x64\AppKernel.dll build-msvc\Release\appkernel-minimal.exe
build-msvc\Release\appkernel-minimal.exe
```

示例的 `CMakeLists.txt` 默认使用包内 `cmake/` 目录，也可以通过
`-DYumeDiskAppKernel_DIR=<包内 cmake 目录>` 覆盖。其他工程可直接
`find_package(YumeDiskAppKernel CONFIG REQUIRED)` 并链接 `YumeDisk::AppKernel`：

```cmake
find_package(YumeDiskAppKernel CONFIG REQUIRED)
target_link_libraries(my_host PRIVATE YumeDisk::AppKernel)
```

配置同时提供：

- 目标 `YumeDisk::AppKernel`：按编译器自动选择 MSVC `.lib` 或 MinGW `.dll.a`，并设置
  `include/` 头文件目录与 `bin/x64/AppKernel.dll` 作为 `IMPORTED_LOCATION`。
- 变量 `YumeDiskAppKernel_INCLUDE_DIRS`、`YumeDiskAppKernel_RUNTIME_DLL`。

运行时需要把 `bin/x64/AppKernel.dll` 放到宿主可执行文件同目录或 `PATH` 中。

## 不使用 CMake

包含 `include/`，链接对应导入库，并部署 `bin/x64/AppKernel.dll`：

```bash
gcc -std=c11 -Iinclude examples/minimal/main.c ^
    lib/mingw/x64/libAppKernel.dll.a -o appkernel-minimal.exe
```

MSVC 命令行在开发者命令提示符中：

```bat
cl /nologo /TC /std:c11 /Iinclude examples\minimal\main.c
   /link lib\msvc\x64\AppKernel.lib /OUT:appkernel-minimal.exe
```

## 版本与 ABI

- 组件版本：`{{VERSION}}`（`YUMEDISK_COMPONENT_VERSION_BE`，`AK_VERSION_BE` 与其同值）。
- 公开 ABI：纯 C ABI，调用约定 `AK_CALL`（`__cdecl`），句柄为 32 位不透明 id。
- 当前仅支持 Windows x64，同时支持 MSVC 与 MinGW 宿主。

完整接口、回调、事件和接入检查清单见 [`docs/AppKernel-SDK文档.md`](./docs/AppKernel-SDK文档.md)。
