# img SDK 最小插件示例（`.ydex`）

本示例只使用公开头文件 `include/img/img_plugin.h`，实现一个固定容量的 flat 单文件
格式，声明扩展名 `.ydex`，编译产物为 `yumedisk-img.example.dll`（Windows）或
`yumedisk-img.example.so`（Linux）。它不依赖 `yumedisk-mkfs` 内部代码。

## 格式

文件头固定 512 字节，小端序：

| 偏移 | 长度 | 字段 | 值 |
| --- | --- | --- | --- |
| 0 | 8 | magic | `YUMEDEX\0` |
| 8 | 4 | version | `1` |
| 12 | 4 | header_size | `512` |
| 16 | 8 | capacity_bytes | 逻辑容量，创建时取 `create_size_bytes` |
| 24 | 8 | data_offset | `512` |
| 32 | 480 | reserved | 0 |
| 512 | capacity | 数据区 | 逻辑盘 `[0, capacity)` |

行为：

- `OPEN_EXISTING` 打开并校验头与文件长度；`MUST_CREATE` 排他新建；
  `ALLOW_CREATE` 存在则打开、不存在则新建；`READ_ONLY` 拒绝写入、填充；
  `SAFE_REPAIR` 对干净镜像为 no-op。
- `open` 签名使用 ABI 2：接收 `img_open_result*`，入口校验 `struct_size` 并把
  `image_state` 先置为 `UNKNOWN`；打开或创建成功填 `CLEAN`，头或布局错误返回
  `LAYOUT_ERROR` 并填 `UNREPAIRABLE`，`MUST_CREATE | SAFE_REPAIR` 返回
  `UNSUPPORTED` 且不创建文件（该组合在第一方公共层也统一拒绝）。
- `read_at` / `write_at` / `fill_range` / `flush` / `close` 完整实现；
  `flush` 执行 `fflush` + `fsync` / `_commit`。
- `resize` 返回 `IMG_STATUS_UNSUPPORTED`。
- `sector_size` 接受 `0` 或 `512`，其他值返回 `UNSUPPORTED`。

## 构建

在 SDK 包根目录执行。

MinGW：

```bash
cmake -S examples/minimal-plugin -B build-plugin-mingw -G "MinGW Makefiles"
cmake --build build-plugin-mingw
```

产物：`build-plugin-mingw/yumedisk-img.example.dll`。

MSVC（生成器名按本机 Visual Studio 版本替换）：

```bash
cmake -S examples/minimal-plugin -B build-plugin-msvc -G "Visual Studio 17 2022" -A x64
cmake --build build-plugin-msvc --config Release
```

产物：`build-plugin-msvc/Release/yumedisk-img.example.dll`。

Linux（GCC / Clang）：

```bash
cmake -S examples/minimal-plugin -B build-plugin-linux
cmake --build build-plugin-linux
```

产物：`build-plugin-linux/yumedisk-img.example.so`。

## 用宿主验证

把产物复制到宿主可执行文件同目录，例如 Windows：

```bat
copy build-plugin-mingw\yumedisk-img.example.dll host\windows-x64\
cd host\windows-x64
yumedisk-mkfs.exe --list
yumedisk-mkfs.exe --format example --file-system fat16 --path disk.ydex --new 16
yumedisk-mkfs.exe --format example --file-system fat16 --path disk.ydex --yes
```

Linux：

```bash
cp build-plugin-linux/yumedisk-img.example.so host/linux-amd64/
cd host/linux-amd64
./yumedisk-mkfs --list
./yumedisk-mkfs --format example --file-system fat16 --path disk.ydex --new 16
./yumedisk-mkfs --format example --file-system fat16 --path disk.ydex --yes
```

`--list` 应列出 `example` 与 `.ydex`，格式化后再次打开应成功。
