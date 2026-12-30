# YumeDisk img SDK {{VERSION}}（{{PLATFORM_LABEL}}）

本包是 YumeDisk 客户端 `{{VERSION}}` 配套的公开插件开发 SDK：包含纯 C 公开头文件、
CMake 辅助模块、最小示例插件，以及可直接使用的 `yumedisk-mkfs` 宿主和内置 `raw`
插件。第三方插件不链接 `mkfs` 内部库，也不需要重新编译宿主。

## 包内容

```text
include/img/img_status.h                返回码与 img_status_string
include/img/img_io.h                    img_io 结构体与内联访问函数
include/img/img_plugin.h                插件入口、描述结构和打开参数
cmake/YumeDiskImgPlugin.cmake           add_yumedisk_img_plugin(...) 辅助函数
examples/minimal-plugin/                最小示例插件（.ydex，flat 单文件格式）
host/{{HOST_DIR}}/{{HOST_EXE}}          宿主可执行文件
host/{{HOST_DIR}}/yumedisk-img.raw.{{PLUGIN_EXT}}   随包内置 raw 插件
docs/img-sdk.md                         完整 img SDK 文档（包内自包含）
README.md                               本说明
LICENSE
manifest.json                           包元数据与文件哈希
SHA256SUMS                              包内文件校验和
```

## 快速开始

在包根目录构建最小示例插件：

Windows（MinGW）：

```bash
cmake -S examples/minimal-plugin -B build-plugin -G "MinGW Makefiles"
cmake --build build-plugin
copy build-plugin\yumedisk-img.example.dll host\windows-x64\
```

Windows（MSVC，生成器名按本机 Visual Studio 版本替换）：

```bash
cmake -S examples/minimal-plugin -B build-plugin-msvc -G "Visual Studio 17 2022" -A x64
cmake --build build-plugin-msvc --config Release
copy build-plugin-msvc\Release\yumedisk-img.example.dll host\windows-x64\
```

Linux：

```bash
cmake -S examples/minimal-plugin -B build-plugin
cmake --build build-plugin
cp build-plugin/yumedisk-img.example.so host/{{LINUX_HOST_DIR}}/
```

然后用宿主验证（Windows 示例，Linux 使用 `./{{HOST_EXE}}`）：

```bash
cd host/{{HOST_DIR}}
{{HOST_EXE}} --list
{{HOST_EXE}} --format example --file-system fat16 --path disk.ydex --new 16
{{HOST_EXE}} --format example --file-system fat16 --path disk.ydex --yes
```

`--list` 应列出 `example` 格式及 `.ydex` 扩展名；`--new 16` 创建 16 MiB 逻辑盘并
格式化为 FAT16；带 `--yes` 的再次执行重新打开已有镜像并完成格式化。

## 自定义插件

插件命名为 `yumedisk-img.<format>.{{PLUGIN_EXT}}`（格式名仅 `[a-z0-9][a-z0-9_-]*`），
放在 `yumedisk-mkfs` 同目录即可被 `--format <format>` 或 `AUTO` 加载。插件导出：

```c
IMG_PLUGIN_ENTRY const img_plugin_desc* yumedisk_img_plugin_entry(void);
```

在 CMake 工程中复用本包辅助模块：

```cmake
list(APPEND CMAKE_MODULE_PATH "<sdk-root>/cmake")
include(YumeDiskImgPlugin)
add_yumedisk_img_plugin(my_plugin
    FORMAT myformat
    SOURCES my_plugin.c
)
```

`add_yumedisk_img_plugin(...)` 自动设置 C11、隐藏符号可见性、无 `lib` 前缀，并输出
`yumedisk-img.<format>.dll` / `.so`。

## 版本与 ABI

- 客户端版本：`{{VERSION}}`（SDK 包版本跟随客户端发布版本）。
- 插件 ABI：`IMG_PLUGIN_ABI_VERSION == {{IMG_PLUGIN_ABI_VERSION}}`；`open`
  需要填写必填参数 `img_open_result`，返回本次打开镜像的 `image_state`。
- 宿主与第三方插件使用同一 ABI 版本；加载器校验入口、`abi_version`、
  `struct_size` 与扩展名声明，ABI 1 插件直接报版本不匹配。

完整 `img_io` 语义、状态码、插件 ABI 与 `AUTO` 选择规则见
[`docs/img-sdk.md`](./docs/img-sdk.md)，最小插件说明见
[`examples/minimal-plugin/README.md`](./examples/minimal-plugin/README.md)。
