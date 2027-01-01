# ByteIO SDK {{VERSION}} · ABI {{BYTEIO_ABI_VERSION}}

一个 `byteio` 描述一段有界字节空间。它可以指向内存、磁盘或其他实现。提供者持有资源，消费者只能在约定的有效期内读、写、填充和同步。

## 运行跨语言示例

Windows x64 使用 Git Bash 与 MinGW，Linux x86_64 使用 Bash 与 GCC。还需要支持 edition 2024 的 Rust、Go 1.25.1 或更高版本。首次构建 Go 示例需要下载 `go/go.mod` 中的 purego 或提前准备模块缓存。解压后执行：

```bash
bash examples/run_matrix.sh
```

脚本在临时目录中构建三个库和一个 [C 宿主](examples/host.c)，退出时清理。每对语言在独立进程运行，成功输出九行 `PASS`。Go 绑定自身不需要 cgo；示例通过 `-buildmode=c-shared` 导出组件入口，需要 cgo。

## 读代码

从 [C](examples/memory.c)、[Rust](examples/memory.rs) 或 [Go](examples/memory.go) 中的 `demo_use` 开始。三个示例使用相同的数据：在偏移 1 写入 `ABC`，将中间字节填为 `!`，同步后读回 `00 41 21 43 00`，检查边界及零长度访问。再看 `demo_create` 如何提供 64 字节内存，`demo_destroy` 如何在消费者返回后释放它。三个 `demo_*` 符号仅由示例约定。内存同步只保证本进程可见。

## 接入自己的程序

- C：添加 `include/` 到头文件搜索路径，包含 [byteio.h](include/byteio.h)。
- Rust：在 `Cargo.toml` 的 `[dependencies]` 使用 `byteio = { path = "../sdk/rust" }`，按实际解压路径调整。
- Go：使用 `go mod edit -require=yumedisk/byteio@v0.0.0 -replace=yumedisk/byteio=../sdk/go`，导入 `yumedisk/byteio` 后执行 `go mod tidy`。

参阅[绑定说明](docs/byteio-sdk.md)和[行为规范](SPEC.md)。跨模块示例仅验证 64 位描述符。校验包内文件可执行 `sha256sum -c SHA256SUMS`。
