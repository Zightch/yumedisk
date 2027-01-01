# mkfs

`yumedisk-mkfs` 是独立的纯 `C` 离线镜像格式化工具，当前构建第一方 RAW / VDI / VMDK / QCOW2 格式插件（VMDK 支持四种基础盘类型与父子差分盘；QCOW2 支持 v3 standalone 基础盘、zero/discard、resize 与受限相对路径的 backing 链/外部快照 overlay）；VHD、VHDX 和 VMDK/QCOW2 后续阶段见 [mkfs 文档](./mkfs.md#9-后续格式计划)。

## 索引

- [mkfs 文档](./mkfs.md)
- [VDI 插件](./vdi.md)
- [VMDK 插件](./vmdk.md)
- [VMDK 格式调研](./vmdk-research.md)
- [QCOW2 插件](./qcow2.md)
- [QCOW2 格式调研](./qcow2-research.md)
- [公开 SDK 与插件 ABI](../../public/img-sdk.md)

## 固定职责

- 一次性命令行工具，不是常驻进程
- `cmd` 负责参数解析、交互确认、插件打开/关闭与退出码编排
- `loader` 负责格式名检查、动态加载、ABI、扩展名校验与模块保活
- `partition` 负责 GPT/MBR 规划、不可变计划句柄、有界分区 ByteIO 和分区表写入，不写盘规划
- `fs` 负责消费分区 ByteIO 的 FAT16/FAT32/exFAT/NTFS 格式化
- `format` 负责整盘规划、校验、分区格式化、写表和整盘同步的编排，支持复用预检计划
- `common` 提供共享 `mkfs_status` 与字节/对齐工具
- `include/mkfs/` 提供可直接链接的公开 C 接口；`examples/minimal-format/` 是不依赖 CLI/loader/Media 的最小内存整盘示例
- `formats/raw`、`formats/vdi`、`formats/vmdk`、`formats/qcow2` 产出 `yumedisk-img.<format>.dll/.so` 格式插件
- `formats/common` 统一第一方插件的打开标志、排他创建、64 位定位、截断、持久化屏障、Windows UTF-8 路径打开和跨平台文本编码严格解码为 UTF-8

`yumedisk-mkfs` 不链接任何格式插件；插件放在可执行文件同目录，运行时由加载器加载。格式化核心组件不依赖 `img_instance`、插件加载器、CLI、Media 或路径，整盘 ByteIO 始终由调用方持有并在最后释放。
