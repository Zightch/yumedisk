# 固定容量镜像插件

从解压根目录运行（CMake ≥ 3.18，C11，Windows 使用 MinGW x64 或 MSVC x64 开发者终端）：

```sh
cmake -S examples/minimal-plugin -B out -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build out
cd out
ctest --output-on-failure
```

Linux 未安装 Ninja 时可省略 `-G Ninja`。CTest 通过 [check.c](check.c) 动态加载模块，排他创建 `roundtrip.ydex`，填充、写入并同步，关闭后只读重开并检查数据与错误码。测试结束删除本次创建的文件。宿主验证命令见[包说明](../../README.md)。

1. [minimal_plugin.c](minimal_plugin.c) 导出描述表和 `open`，每个实例持有一个文件流。流锁覆盖定位与整笔传输。停止所有访问后再关闭；关闭前显式检查 `flush`。
2. [ydex.c](ydex.c) 识别 `YUMEDEX\0` 文件头。偏移 8、12、16、24 依次存放小端版本号 1、头长 512（各 32 位）、容量、数据偏移 512（各 64 位）。逻辑地址 0 从头后开始。支持 512 字节扇区、最大 1 TiB、固定容量，无自动修复。
3. [file.h](file.h) 隔离 Windows UTF-8 路径、独占创建、64 位定位和平台同步。该示例没有跨实例写锁，宿主必须避免并发打开同一文件写入。
