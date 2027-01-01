# AppKernel SDK {{VERSION}} · Windows x64

先运行[版本检查示例](examples/minimal/README.md)。它只查询组件，不创建会话或磁盘。使用已安装的 YumeDisk 驱动；开发包不包含安装程序。

在自己的 CMake 工程设置 `YumeDiskAppKernel_DIR` 为本包的 `cmake` 目录，然后：

```cmake
find_package(YumeDiskAppKernel CONFIG REQUIRED)
target_link_libraries(my_host PRIVATE YumeDisk::AppKernel)
```

导入目标提供 [appkernel.h](include/appkernel.h) 和协议头，按工具链选择 `lib/msvc/x64/AppKernel.lib` 或 `lib/mingw/x64/libAppKernel.dll.a`。把 `bin/x64/AppKernel.dll` 部署到程序所在目录。`AK_VERSION_BE` 与 `YUMEDISK_COMPONENT_VERSION_BE` 一致，使用 C 调用约定。接入流程和回调约束见 [AppKernel SDK 文档](docs/AppKernel-SDK文档.md)。
