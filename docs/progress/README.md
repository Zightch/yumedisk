# 进度归档

按日期写入 `YYYY-MM-DD.md`，只记录已完成事实、验收结果和已确定的约束。一天存在多个
归档文件（审计原文、专题修复等）时，改为 `YYYY-MM-DD/` 目录，主文件仍是
`YYYY-MM-DD.md`，其余文件按内容命名；索引只链主文件和确实需要单独引用的专题文件。

2026-05 的历史 progress 保留当时用词，后续审计不按新规则回溯。

最新归档：[2027-01-01](./2027-01-01.md)。ByteIO 五阶段迁移已完成。ByteIO 作为项目内 SDK 随源码使用，对外发布 AppKernel 和 img 两套 SDK，共四个归档。第五阶段仅交付文件管理器后续计划，未实现文件管理功能。img ABI 1 已发布并冻结，下一发布版为 ABI 2；历史进度中的 3、4 是当时的未发布开发编号。ByteIO ABI 保持 1。

## 近期归档

- [2027-01-01 网络盘性能复核](../validation/network-disk-performance-2027-01-01.md)：ByteIO 迁移前后与 CLI、Tauri 的 16 项五轮对照，含历史差异、写后读专项、后台写回及 Slot / RAW 并发修复。

- [2027-01-01](./2027-01-01.md)：ByteIO 阶段三 mkfs 拆分完成：新增独立 `mkfs_status`/`mkfs-common`、公开分区组件（规划、有界分区 ByteIO、写表）、公开文件系统组件（FAT16/FAT32/exFAT/NTFS，仅消费分区 ByteIO 与几何）和整盘格式化编排（规划→校验→分区格式化→释放分区上下文→写表→整盘同步，失败步骤可观察），CLI 保留插件/修复/确认/退出码并通过 MinGW/MSVC/Debian GCC CTest 10/10、三份镜像边界测试、C/Rust/Go 独立 ByteIO 提供者公共 ABI 实测、32 组 qemu-img/sfdisk/blkid/fsck 外部工具检查、干净目录最小示例链接和 img-host/SDK/server 插件查找回归，布局对照 8 组排除随机 ID/时间后匹配；随后移除阶段三分册与总待办入口；同日补修 `--new` 创建前无写入布局预检、不可变计划句柄与跨组件单次计划复用，并保留可变布局严格校验与实际容量一致性拒绝。ByteIO 阶段二 Storer 两段式启动完成：独立 `internal/backend` 准备并持有 RAM/RAW mmap/普通文件 ByteIO/插件嵌入 ByteIO，统一 `storage.Access`/`Store` 与 32 位构建保护，网络侧只消费 `Prepared` 并按序停止会话、在途访问、通知、同步和释放；通过表驱动后端/存储测试、导出/监听/注册/关闭/同步失败注入、C/Rust/Go 实际提供者注入 Storer 测试、Windows/Debian 全量 `CGO_ENABLED=0` 与竞态测试、五架构交叉编译、以及 Windows whole 和 Debian gateway+storer 两种模式的内存/RAW mmap/文件 ByteIO/插件实际客户端写入读回重挂、重连、只读拒写与写后通知抓包验收；同步 server 文档与待办，移除阶段二分册与入口；阶段四新增 App-owned/ByteIO 架构总览与平台矩阵、ByteIO SDK 公开契约与组件接口核对、全站旧术语/链接清理、network-media SVG 与 PNG 重新导出；新增 `tools/sdk` `byteio` 目标与模板、测试，产出 AppKernel/img/ByteIO 五个归档并完成归档清单/权限/哈希核对，Windows x64 与 Debian x86_64 解压包 C/Rust/Go 3×3 全通过，Linux arm64 用 qemu 模拟验证；最终归档保留在 `dist/sdk/`
- [2026-12-31](./2026-12-31.md)：img SDK 阶段一专项收敛到 ABI 4：`img_instance` 88 字节并删除 `img_io_*` 字节包装，直接暴露嵌入 ByteIO，迁移 C/Rust/Go 加载器、第一方插件、mkfs 分区/格式化、SDK 与活动文档；完成 MinGW/MSVC/Debian 构建与 CTest、Rust/Go 回归、SDK 实际打包独立示例验证与 Win11 ABI 4 挂载/写读/卸载/重挂/修复冒烟。ByteIO 方案替代 BlockView SDK 方案；确定 App-owned 与 ByteIO 的分工、Media 生命周期职责、Storer 两段式启动和五阶段待办范围（文件管理器仅规划）；完成阶段一：根目录 `byteio/` 标准与 Windows/Debian 11 3×3 动态互调、BackendRust/应用 Media 收敛、Cache/网络会话 ByteIO 与跨语言 Cache 多层动态测试、img 插件 ABI 3 与 OtherFmtFileMedia 直接透传及 MinGW CTest/Rust/Go 回归；补记并更正提前移除阶段一分册的表述，补齐插件提供端 ByteIO 并发保护、吞吐/复制次数对照、当前版本 Win11 rust-cli/tauri 挂载/读写/重挂/弹出/显式修复与取消/自动挂载/只读/不可修复哈希矩阵、Win11 MSVC/MinGW 与 Debian GCC ABI 3 mkfs/插件/CTest 及 Go server 验证，全部验收通过后移除阶段一入口与分册
- [2026-12-30](./2026-12-30.md)：VDI/VMDK/QCOW2 边界与崩溃一致性测试矩阵（元数据增长/4 GiB+ 偏移/差分盘/跨 extent/resize/discard/真实挂载 4.5 GiB 文件/外部互操作）；修复 VDI 未提交非零整块尾部恢复；QCOW2 实现 `SAFE_REPAIR` 受限泄漏/过度引用 refcount 修复（等价 `qemu-img check -r leaks` 的 over-reference 下调）；img SDK ABI 升到 2（`img_open_result`/`ImageState`、普通打开零写入、可写 `SAFE_REPAIR` 修复、统一 `MUST_CREATE | SAFE_REPAIR` 拒绝）；mkfs 新 CLI（`--file-system`/`-fs`、`--format`/`-fmt`、`--repair`/`-r`）与交互修复流程；windows/img-host 与 server 绑定 `ImageState`/`OpenError`；同步格式插件、SDK、CLI 与下游文档
- [2026-12-27](./2026-12-27.md)：QCOW2 调研与测试工具/Alpine QCOW2 虚拟机准备；QCOW2 v3 插件阶段 1–3（standalone 数据面、zero/discard/resize、backing 链与外部快照、路径策略）实现及 MinGW/MSVC/Linux/QEMU 5.2 外部验证；代码收敛与失败路径修复；本机 rust-cli 挂载 QCOW2 写入 NTFS 后由 Alpine 实机读回验证；全部插件与 tauri-client 重建并部署 VM11；server 接入 vdi/vmdk/qcow2 插件（内置 raw/mmap、AUTO 与保留名跳过、文件不存在不创建、purego 动态加载、amd64/arm64 支持）；storer 三格式 128 MiB 硬盘经 rust-cli 格式化写入后由 VM Debian QEMU/qemu-nbd/ntfs-3g 验证一致；修复 QEMU VMDK 无前导零 CID 兼容；新增自包含 Go SDK 打包工具与 `docs/public/sdks.md`，产出 AK SDK（Windows x64，versionbe 0.1.2.3）与 img SDK（跟随客户端版本 alpha6.4，Windows x64/Linux amd64/Linux arm64，arm64 在 VM Debian 交叉编译并用 qemu-aarch64 验收）
- [2026-12-26](./2026-12-26.md)：rust-cli/img-host 插件层与 tauri-client 动态格式接入；KMDF 上报最大盘数、组件协议升级 0.1.2.3；host-runtime 与 mkfs 收敛、Windows 排他创建修复；0.1.2.3 驱动构建代签与本机/VM11 部署；VMDK 调研、五阶段插件实现（monolithicSparse/monolithicFlat/split、父子差分、校验修复、discard/compact/resize）及 QEMU/VirtualBox/libvmdk 外部互操作验收；VDI/VMDK 插件代码按开发原则收敛；VMDK 真机挂载 VM10 与 descriptor 编码严格解码/白名单；tauri-client 与全部插件重建后部署 VM11
- [2026-12-25](./2026-12-25.md)：mkfs 自包含格式插件架构重构（RAW/VDI、公开 img SDK、加载器、`--list` 参数）；alpha6.4 构建与安装包/发布标签；VDI 标准兼容与父子差分盘（FREE/ZERO、UUID 父链、DIFF discard/compact/resize）；VHD/VHDX 占位移除与磁盘格式计划
- [2026-12-24](./2026-12-24.md)：rust-cli 三二进制收敛与命令面整理；vm_debian + vm_win11 联调（net-only 探针、generic 命令面与数据完整性、compact 切换、gateway 重启恢复、驱动锁互斥、tests 八套件 20 轮）；storer 内存盘下网络盘 16 项读写性能
- [2026-12-23](./2026-12-23.md)：network-core 错误分类与并发/关闭语义收敛（fatal/可重试连接损坏、会话级损坏自动重连、tokio 统一 DNS/TCP/TLS/Hello 5 秒 bootstrap、close_all 硬断、握手/恢复/compact 串行与绑定代次隔离、分片首错门、通知暂存、端点/恢复状态收敛）；compact 码表/适配器/编码失败/NaN 收敛；host 全量回归与回环联调
- [2026-12-22](./2026-12-22.md)：BackendRust 边界与窗口收口（建盘中盘不可见/删除返回 DiskCreating、
  拆除跳过排队提交与停止作业、StopRequest 事件只在接受后投递、无暂存 StopResult 不建提交线程、
  AK/KMDF 参数上限、零长度租约、close panic 守卫、轮询错误置 Broken）；W1 背压态（暂停新租约 +
  有直写租约时允许有界超限、低水位恢复）；槽路径单/双盘 16 项矩阵 3 轮复测无退化（页路径未测）；
  network-core 迁到根目录并跨平台重写（极小公开面、运行时/端点/连接/逻辑会话四职责、compact 插件注入）、
  compact Rust 纯编解码重写与共享 `CompactCodec` 适配、rust-cli/tauri-client/yddr-product 联动及验收
- [2026-12-21](./2026-12-21.md)：BackendRust v2 待办重新激活与 `model.md` 定稿；
  BackendRust 从零重写（Session/Disk/Media/Event、每盘惰性提交者、介质闸门）与主代理验收修正，
  rust-cli 最小适配及 VM 快速冒烟（normal-200 5 轮、session-close-200 3 轮 errors=0）；
  server 修改在 vm_debian 内存盘上的联调（含修复 gateway 明文 TLS 被拒）
- [2026-12-17](./2026-12-17.md)：三端协议校验收紧与会话启动/事件通道时序（逐字段回复校验、
  写槽头范围与批完成长度校验、写事件去墓碑与已发分片结算后交付、事件线程先于 Running、
  电源 Sleep/Offline 区分）；开发基线复测与从 AppKernel 设计文档移出的实测记录
- [2026-12-16](./2026-12-16.md)：devid 重构、写批逐项结果与 ack 逐项码、数据面与拆除路径
  多轮清理/重构、BackendRust build.rs 与子设备等待修复；完整回归（八套件）与 96 项性能
  矩阵；关闭/电源实测与新盘早期裸写诊断记录
- [2026-12-14](./2026-12-14.md)：第八轮修复验收（G8-05 写批结果语义）、修订命令的短命令
  48 字节头与窗口处理、审计条目修复与验收结果
- [2026-12-13](./2026-12-13.md)：单点收尾（section 访问权、写事件 `TotalSeq` 上限与一次
  失败回调、旧符号/旧命令名/三计数注释清理）与 D1 依赖（Attach 后复核行归属、FindDisk
  锁内快照 generation、Preparing 数据面方案 A、Broken 会话外部移除、文档
  V2-5/V6-5/V8-4；`SYNCHRONIZE CACHE` byte1 已按 WDK 统一为 `Cdb[1] == 0`）
- [2026-12-12](./2026-12-12.md)：第七轮审计前置一/二（心跳本地应答、批 1/2/3、
  A owner 模型、B flush/弹出、C 边界、D1；协议去 staging、`write_event_finished`、
  StopRequest/StopResponse、BackendRust 最小适配、D2 队列固定容量）；D1/D2/D3/D5、
  `DeviceRemoved` 改名与 W1-N1 完成，BackendRust v2 已归档暂停；后续页路径选择 3 与
  P3 清理见 [`docs/tmp/2026-12-12-driver-ak-followups.md`](../tmp/2026-12-12-driver-ak-followups.md)
- [2026-12-07](./2026-12-07.md)：驱动重写全程（模型确立、控制器/状态表实现、六个启动缺陷与 0xD1
  的调试、back 标定、页交付开关、零背景审计与复核、结构改造、200 轮与竞争套件、网络盘弹出、
  16 项矩阵验收）
- [2026-12-06](./2026-12-06.md)：驱动重设计（主干三平面四交接点、控制器与事件/命令模型、
  单一状态表、耦合面极大连通分量、全栈等待收束审计、句柄重构审计）
- [2026-12-05](./2026-12-05/2026-12-05.md)：评审定夺落地（gateway 按序屏障、renegotiate 等待、
  typed remove outcome、media 无期限等待、两步同步、YDDR 预算诊断、C5 共用 bootstrap）；
  附 [第六轮审计](./2026-12-05/第六轮审计.md) 与 [第六轮审计复核](./2026-12-05/第六轮审计复核.md)
- [2026-12-04](./2026-12-04.md)：关闭、暂停与生命周期收口（写路径闸门、SCSI 全栅栏、
  `AkRemoveDisk`/`AkClose` 确定返回、BackendRust 单一拆除 owner、Discard 口径、
  pause 准入标记、cache 默认 100ms）
- [2026-12-03](./2026-12-03/2026-12-03.md)：四轮审计修复（`04de8a90`、`d27ffcd6`、
  `6f139f17`、`ae0281c6`）、ack 指针校验回归修复，以及关闭路径 fail-fast（删除
  abandon）；附 [第一轮审计](./2026-12-03/第一轮审计.md)、
  [第二轮审计](./2026-12-03/第二轮审计.md)、[第三轮审计](./2026-12-03/第三轮审计.md)、
  [第四轮审计](./2026-12-03/第四轮审计.md)、[第五轮审计](./2026-12-03/第五轮审计.md)
  与 [第五轮审计复核](./2026-12-03/第五轮审计复核.md)，以及
  [审计复核索引](../validation/审计复核索引.md)
- [2026-12-02](./2026-12-02.md)：tauri-client 适配当前 cache、匹配对与公网对比
- [2026-12-01](./2026-12-01/2026-12-01.md)：压缩识别矩阵执行、flush 统一、整段读、
  预取梯子；附 [cache 优化历程](./2026-12-01/cache-optimization-journey.md)
- [2026-11-30](./2026-11-30.md)：压缩识别矩阵与公网文件通道、4 字节帧、cache 七项增量改造
- [2026-11-25](./2026-11-25.md)：方向术语与 cache 慢链路方向定位
- [2026-11-24](./2026-11-24.md)：文件盘 mmap 与页直接交付
