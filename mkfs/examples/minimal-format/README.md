# 最小整盘格式化示例

`main.c` 实现一个调用方持有的可写内存整盘 ByteIO，并直接调用 `mkfs_format_disk` 完成
GPT + FAT16 单分区格式化。示例不包含文件路径、插件加载器、命令行或 Media，最后释放自己
分配的内存。

在仓库构建 `mkfs` 后，可从任意干净目录编译运行（静态库位于 CMake 产物目录）：

```bash
cmake -S mkfs -B build/mkfs -DCMAKE_BUILD_TYPE=Release
cmake --build build/mkfs
mkdir -p /tmp/mkfs-minimal && cd /tmp/mkfs-minimal
gcc -std=c11 -Wall -Wextra -Wpedantic \
  -I /path/to/repo/mkfs/include -I /path/to/repo/byteio/include \
  /path/to/repo/mkfs/examples/minimal-format/main.c \
  /path/to/repo/build/mkfs/Release/libmkfs-format.a \
  /path/to/repo/build/mkfs/Release/libmkfs-fs.a \
  /path/to/repo/build/mkfs/Release/libmkfs-partition.a \
  /path/to/repo/build/mkfs/Release/libmkfs-common.a \
  -o minimal-format
./minimal-format
```

Windows MinGW 使用同样的编译命令，产物为 `minimal-format.exe`；MSVC 使用 `cl` 和对应
`.lib`。成功输出包含 `formatted fs=fat16 partition=gpt` 和一次整盘 `flush_count=1`。
