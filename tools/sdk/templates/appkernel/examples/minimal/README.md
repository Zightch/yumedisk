# AppKernel 最小 C 示例

`main.c` 只包含 `<appkernel.h>`，通过 `AkQueryComponentVersions` 调用 DLL 中的导出函数；
没有驱动时只打印失败状态并正常退出，用于验证头文件、导入库与 DLL 链路。

## 构建

在 SDK 包根目录执行。

MinGW：

```bash
cmake -S examples/minimal -B build-mingw -G "MinGW Makefiles"
cmake --build build-mingw
copy bin\x64\AppKernel.dll build-mingw\appkernel-minimal.exe
build-mingw\appkernel-minimal.exe
```

MSVC（Visual Studio 生成器名称按本机版本替换）：

```bash
cmake -S examples/minimal -B build-msvc -G "Visual Studio 17 2022" -A x64
cmake --build build-msvc --config Release
copy bin\x64\AppKernel.dll build-msvc\Release\appkernel-minimal.exe
build-msvc\Release\appkernel-minimal.exe
```

不使用 CMake 时：

```bash
gcc -std=c11 -I../../include main.c ../../lib/mingw/x64/libAppKernel.dll.a -o appkernel-minimal.exe
```

```bat
cl /nologo /TC /std:c11 /I..\..\include main.c /link ..\..\lib\msvc\x64\AppKernel.lib /OUT:appkernel-minimal.exe
```

运行时把 `bin/x64/AppKernel.dll` 放在可执行文件同目录或 `PATH` 中。
