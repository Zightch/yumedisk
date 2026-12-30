## 7. SDK 包内容

本 SDK 包包含公开头文件 `include/img/`、CMake 辅助模块
`cmake/YumeDiskImgPlugin.cmake`、最小示例插件 `examples/minimal-plugin/`，以及可直接
运行的宿主 `host/<platform>/yumedisk-mkfs` 和内置 raw 插件
`host/<platform>/yumedisk-img.raw`（Windows 为 `.dll`，Linux 为 `.so`）。

- 示例插件声明 `.ydex` 扩展名，实现 512 字节头 + 固定容量 flat 单文件格式，覆盖
  `OPEN_EXISTING` / `ALLOW_CREATE` / `MUST_CREATE` / `READ_ONLY` /
  `SAFE_REPAIR`（干净镜像 no-op）、读、写、填充、刷盘、关闭；`open` 填写
  `img_open_result`（成功 `CLEAN`，头或布局错误 `LAYOUT_ERROR + UNREPAIRABLE`，
  `MUST_CREATE | SAFE_REPAIR` 返回 `UNSUPPORTED + UNKNOWN`）；`resize` 返回
  `IMG_STATUS_UNSUPPORTED`。源码见
  [`examples/minimal-plugin/minimal_plugin.c`](../examples/minimal-plugin/minimal_plugin.c)，
  构建与验证步骤见 [`examples/minimal-plugin/README.md`](../examples/minimal-plugin/README.md)。
- `cmake/YumeDiskImgPlugin.cmake` 提供 `add_yumedisk_img_plugin(...)`，自动设置 C11、
  隐藏符号可见性、无 `lib` 前缀，并输出 `yumedisk-img.<format>.dll/.so`。
- 宿主只从可执行文件同目录加载 `yumedisk-img.<format>.dll/.so`；把自建插件产物复制到
  `host/<platform>/` 后运行 `yumedisk-mkfs --list` 即可确认被发现。
- 包内不包含 `mkfs` 内部实现源码或测试；第三方插件只依赖公开头文件和 C11 编译器。
- 包根目录的 `manifest.json` 记录 SDK 名、客户端版本（`package_version`）、ABI、目标
  平台与文件哈希；`SHA256SUMS` 覆盖包内全部文件。
- 包根目录 `README.md` 给出本平台构建与运行示例；`LICENSE` 为仓库许可证。

## 8. 版本与兼容约束

- 公开头文件和宿主来自客户端版本 `{{VERSION}}` 对应的 `yumedisk-mkfs` 构建。
- 插件 ABI 版本固定为 `IMG_PLUGIN_ABI_VERSION`（当前 `{{IMG_PLUGIN_ABI_VERSION}}`）；升级 ABI 时包清单会同步
  记录 `img_plugin_abi_version`。ABI 1 插件由加载器直接报版本不匹配。
- `open` 签名为
  `img_status (*)(const img_open_request*, img_io*, img_open_result*)`；调用方初始化
  `out_result->struct_size = sizeof(img_open_result)`，插件入口校验该字段并把
  `image_state` 先置为 `UNKNOWN` 再按本次打开结果填写。
- 加载器与插件之间只通过 `img_plugin.h` 描述结构和 `img_io` 函数指针交互，不跨边界
  传递 `FILE*`、C++ 对象或由一侧分配、另一侧释放的内存。
- 宿主和插件针对同一 ABI 版本构建；宿主不读取插件文件内容来探测格式。
