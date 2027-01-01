# 查询本机版本

从解压根目录执行。MinGW x64 环境使用 `cmake -S examples/minimal -B out -G Ninja -DCMAKE_C_COMPILER=gcc`；在 MSVC x64 开发者终端把 `gcc` 换成 `cl`。更换编译器时请用新的输出目录。

```bat
cmake --build out
out\appkernel-minimal.exe
```

CMake 自动复制运行库。退出码 `0` 表示头文件、运行库和 KMDF 版本一致，`1` 表示查询失败（检查驱动安装及返回状态），`2` 表示版本不一致。程序不修改系统配置。
