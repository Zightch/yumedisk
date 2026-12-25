# 主题 1：开发者接入

## 定位

面向开发者和折腾党，先用一个可验算的追问抓住注意力：

> 一张 4096×4096 的 RGBA 图片，每个像素 4 字节，正好 64 MiB，
> 能不能直接格式化成 NTFS，当成 Windows 本地磁盘？

先演示“还真可能”，再打开 AK SDK 开发库，按 AppKernel 的 C 接口写一个最小的内存盘，
最后指出图片盘无非是把 `read_bytes` / `stage_write` 里的字节拷贝换成图像像素读写，把实现留给评论区作业。

- 发布顺序：第 2 条（在主题 2 之后发布，承接“想用”到“想自己接一个”的观众）。
- 核心钩子：一张图片，怎么变成 Windows 里一块 64MB 的磁盘？
- 成片目标：横版约 90 秒，竖版约 42 秒。

## 受众

- 对“磁盘不一定是硬件”感到好奇的泛技术观众。
- C/C++/Rust 开发者、Windows 驱动与存储栈爱好者。
- 手里有文件、内存、对象存储或自定义后端，想接入 Windows 的开发者。

## 主线

1. 普遍经验：在 Windows 加新磁盘，通常要插 U 盘、移动硬盘，或者拆机箱加盘。
2. 具体替换：一张 4096×4096 的 RGBA 图片，每个像素 4 字节，正好 `4096×4096×4 = 67,108,864` 字节，即 64 MiB。
3. 质疑与反转：“这怎么可能？” → “把这张图片变成 Windows 本地磁盘，还真可能。”
4. 演示：图片盘挂载，磁盘管理器出现 64MB 磁盘，格式化 NTFS，建文件、写入、读回；原图变成花屏。
5. 教学：打开 AK SDK 开发库，基于 AppKernel 的 C 接口写最小内存盘：`AkOpen` → 准备内存与 `AK_DISK_OPS` → `AkCreateDisk` → 响应线程 `AkWaitResponse`，挂载后格式化并读写文件。
6. 留作业：图片盘无非把 `read_bytes` 和 `stage_write` 里的 `memcpy` 换成图像像素读写，观众自己实现，评论区交作业。
7. 收尾：存储介质，不止硬盘；协议和 SDK 在仓库里。

## 必须讲到的点

1. 容量算术准确：4096×4096×4 = 67,108,864 字节 = 64 MiB（口语说“64MB”）。
2. 图片盘演示必须用副本，格式化会覆盖原图像素；花屏本身是“它真的是块盘”的证据。
3. 教学严格走 **AppKernel C ABI**，也就是 Layer3 探针路线，直接调用 `AppKernel.dll`，不经过 `BackendRust`。
4. 最小槽路径（`PageDelivery=0`）的 `AK_DISK_OPS` 需要：
   - `read_bytes`：按 `OffsetBytes` 把数据拷给 `out_buffer`；
   - `acquire_write_slot_buffer` / `release_write_slot_buffer`：分配、归还写槽缓冲；
   - `stage_write`：把 `data_buffer` 写回内存，并交回替换缓冲；
   - `write_event_finished`：写事件终态；最小演示里没有独立暂存，可只计数；
   - `on_event`：`StopRequest` / `StopResult` / `DeviceRemoved`，最小演示返回 `AkEventHandled`。
5. `read_source` / `write_target` 这类直通回调是可选的性能路径；最小演示全部走拷贝路径，更容易讲清楚。
6. 建盘流程：`AkOpen` → 填写 `AK_DISK_PARAMS` → `AkCreateDisk` → 启动 response 线程调用 `AkWaitResponse` → 收到 `AkResponseDiskOnline`；退出时先 `AkRemoveDisk`，再 `AkClose`。
7. `Media` / `Session::create_disk` 是更高层 `BackendRust` 的宿主抽象；这一期不要混用，只在需要时作为“更上层宿主”的对比提及。

## 不说的内容

- 不把 `Media` 说成 AppKernel 的概念；AppKernel 只有 `AK_DISK_OPS`、`AK_DISK_PARAMS`、`AkCreateDisk` 等 C ABI。
- 不承诺系统盘、启动盘、极端弱网或所有磁盘操作。
- 不把图片盘当作正式产品功能宣传；它是说明“任意存储介质都能映射成块设备”的演示。
- 不宣称图片盘的性能，也不建议拿它存放真实数据。
- 不展示内部私有模块、内部路径和调试日志。
- 不说“任意语言都有一等 SDK”；Rust 宿主可复用 `BackendRust`，C/C++ 直接用 AppKernel C ABI。

## 录制前准备

- 准备 **AK SDK 开发库**示例工程：包含 `AppKernel.dll`、`include/appkernel.h` 和最小宿主骨架（可从 [`Layer3AppKernelProbe`](../../../../windows/Layer3AppKernelProbe/README.md) 简化），录制时填写内存盘回调并运行。
- 准备 **图片盘演示宿主**：同样走 AppKernel C ABI，把 `read_bytes` / `stage_write` 的 `memcpy` 换成对图片解码后 RGBA 字节的读写，用于录制挂载、格式化和花屏画面。
- 两份演示都在测试机或虚拟机里进行，避免误格式化本机磁盘。

## 技术事实出处

- AppKernel C ABI、`AK_DISK_OPS` 与最小接入示例：[`windows/AppKernel/AppKernel-SDK文档.md`](../../../../windows/AppKernel/AppKernel-SDK文档.md)。
- 第三层探针实现与参考：[`windows/Layer3AppKernelProbe/README.md`](../../../../windows/Layer3AppKernelProbe/README.md)。
- 更高层 Rust 宿主抽象（本期不用于教学）：[`windows/BackendRust/BackendRust-SDK文档.md`](../../../../windows/BackendRust/BackendRust-SDK文档.md)。
- 组件分层：[`docs/overview/component-map.md`](../../../overview/component-map.md)。

## 版本

| 文件 | 用途 |
| --- | --- |
| [逐字稿.md](./逐字稿.md) | 横版与竖版旁白、停顿、黑屏大字 |
| [分镜表.md](./分镜表.md) | 逐段画面、字幕、旁白和音效 |
| [素材清单.md](./素材清单.md) | 代码画面、录屏、演示工程和动画元素清单 |
