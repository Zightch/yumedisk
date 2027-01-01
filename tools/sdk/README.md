# 构建 YumeDisk SDK

在仓库根目录用 Go 1.22+ 运行。默认写入 `dist/sdk/`。各包的用途、版本来源和接入方法见[开发包](../../docs/public/sdks.md)。

```bash
go test -C tools/sdk -count=1 ./...
go run -C tools/sdk . -targets byteio
# Windows x64
go run -C tools/sdk . -targets ak,img-windows
# Linux amd64，可单独选择原生或交叉目标
go run -C tools/sdk . -targets img-linux-amd64,img-linux-arm64
```

| 目标 | 构建依赖与步骤 |
| --- | --- |
| `byteio` | 只需 Go 打包工具。读取客户端版本、ByteIO 头、规范与两套绑定。分发示例在 `templates/byteio/examples/`，不依赖仓库测试。 |
| `ak` | CMake ≥ 3.20、Ninja、MinGW-w64 x64 的 `gcc`、Visual Studio C++ 和随附的 CMake。通过 `vswhere` 找到 MSVC；同一源码分别构建两套导入库，随包运行库取 MinGW 构建。 |
| `img-windows` | CMake ≥ 3.18、Ninja 和 MinGW-w64 x64 的 `gcc`。 |
| `img-linux-amd64`、`img-linux-arm64` | 同架构用原生 C 编译器、CMake ≥ 3.18 和构建工具。交叉时需要 `aarch64-linux-gnu-gcc` 或 `x86_64-linux-gnu-gcc` 与目标开发库；默认按 Debian 的 `/usr/<triplet>/lib` 查找。 |

img 构建使用 `Release`，关闭 mkfs 仓内测试，仅构建 `yumedisk-mkfs` 与 `yumedisk-img-raw`。Linux 也可直接提供对应架构的宿主目录，包含 `yumedisk-mkfs` 与 `yumedisk-img.raw.so`。在 Windows 上一次生成全部五包时应提供两个目录：

```bash
go run -C tools/sdk . -linux-amd64-host-dir /path/to/amd64 -linux-arm64-host-dir /path/to/arm64
```

- `-targets` 默认全部，逗号分隔，按首次出现顺序去重。`img-linux` 等同于 `img-linux-amd64`。`-repo` 指定根目录，`-out` 指定输出目录；使用 `go run -C tools/sdk` 时相对路径以 `tools/sdk` 为起点。
- Linux 宿主也可由 `YUMEDISK_LINUX_AMD64_HOST_DIR`、`YUMEDISK_LINUX_ARM64_HOST_DIR` 指定。兼容旧参数 `-linux-host-dir` 和 `YUMEDISK_LINUX_HOST_DIR`（amd64）。导入前检查文件时间、ELF 架构、宿主入口和插件导出；文件时间不能证明二进制来源，应从同一源码构建并验证。不要拿发布归档的固定时间戳作为构建时间。
- `versions.go` 按目标读取版本，`compile.go` 运行工具链，`recipes.go` 选择公开文件与模板，`package.go` 校验链接、路径和文件清单，按固定顺序与时间戳归档。相同输入可重复归档；重新编译的二进制可能带有工具链生成的差异。
- 所选包在输出目录的独立临时目录生成。全部构建和校验通过后逐文件替换；发布中途遇到文件占用时，已成功替换的文件保留。输出每个已发布包的 SHA-256 和路径。工具退出时清理本次构建目录。

## 从发布包验收

每个包解压到独立空目录，先执行 `sha256sum -c SHA256SUMS`。按各包 README 运行示例：AppKernel 分别用 MinGW 和 MSVC 查询本机版本；img 运行 CTest 并用包内宿主加载插件、创建临时镜像；ByteIO 运行 `bash examples/run_matrix.sh`。三语言完整回归独立运行 [`byteio/tests/run_matrix.sh`](../../byteio/tests/run_matrix.sh)，覆盖故障和并发等场景。将原生与模拟运行结果分开记录。
