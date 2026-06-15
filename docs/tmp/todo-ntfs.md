# NTFS 落地待办草案

## 0. 目标

为 `mkfs` 增加一个最小但可挂载的 `NTFS 3.1` 快速格式化实现。

目标边界：

- 面向普通文件镜像，按 raw block device 处理
- 继续沿用当前 `backend -> fs -> cmd` 分层
- `mkfs` 只做命令行单次执行，不引入常驻进程
- 只覆盖必要元数据，不做全盘清零
- 以 `Windows 10 / Windows 11` 可直接识别、挂载、读空目录为第一优先级

非目标：

- 不追求和 Windows `format` 逐字节一致
- 不追求一次性补齐全部 NTFS 高级特性
- 不引入 GPL 代码

## 1. 版本与范围

第一版明确收口到：

- 文件系统版本：`NTFS 3.1`
- 目标平台：现代 `Windows 10 / Windows 11`
- 格式化模式：`quick format`
- 默认簇大小：优先 `4 KiB`
- 首版扇区大小支持：`512` 和 `4096`

说明：

- 现代 Windows 仍普遍使用 `NTFS 3.1`
- 第一版不必追求复杂簇大小策略，优先稳定可挂载
- `--align` 仍视为按扇区给出的对齐参数；NTFS 侧优先保证分区起点、簇布局、关键元数据落点与该对齐兼容

## 2. 代码目录方案

NTFS 不再继续堆在单个 `mkfs/fs/ntfs.c` 中，而是拆到 `mkfs/fs/ntfs/` 目录下。

约束：

- `mkfs/fs/ntfs.c` 保留为 NTFS 格式化入口和编排层
- 真正 NTFS 细节实现下沉到 `mkfs/fs/ntfs/`
- `mkfs/fs/ntfs/` 不新增单独的 `CMakeLists.txt`
- 仍由现有 [mkfs/fs/CMakeLists.txt](/C:/Users/Zightch/Desktop/driver/mkfs/fs/CMakeLists.txt) 统一编译，把 `ntfs/*.c` 直接加入 `mkfs-fs`

建议目录：

```text
mkfs/
  backend/
  cmd/
  fs/
    ntfs.c              # NTFS 入口，只做编排
    ntfs/
      ntfs.h              # NTFS 内部总头
      format.c            # 总流程串联
      plan.c              # 卷布局与关键落点规划
      plan.h
      boot.c              # $Boot 主/备启动区
      boot.h
      record.c            # FILE record / USA fixup / 属性头
      record.h
      attr.c              # resident / non-resident 属性构造
      attr.h
      runlist.c           # data run 编码
      runlist.h
      mft.c               # MFT / MFTMirr / 保留记录
      mft.h
      index.c             # 根目录和 $I30
      index.h
      bitmap.c            # 卷簇位图和 MFT 位图
      bitmap.h
      logfile.c           # 最小可用 $LogFile
      logfile.h
      system_files.c      # $Volume / $AttrDef / $UpCase / $Secure / $Extend
      system_files.h
      tables.c            # 静态表，如 AttrDef / UpCase
      tables.h
```

拆分原则：

- `fs` 层只知道“选择 NTFS formatter 并调用”
- `mkfs/fs/ntfs/` 内部自行管理 NTFS 细节
- `backend` 只提供字节级 `read_at/write_at/zero_range/flush`
- 不在 `fs` 层引入 NTFS 结构细节

## 3. 参考与验证策略

实现参考与验证标准：

- 公开文档和磁盘样本作为一手依据
- `ntfs-3g` / `mkntfs` 作为行为参考和结果对照标准
- 可用 Linux `ntfs3` / `libfsntfs` 的公开结构说明辅助校验

明确约束：

- 可以参考 `ntfs-3g` 的布局策略、元文件集合、镜像结果
- 可以用 `mkntfs` 生成同尺寸镜像做十六进制对照
- 不直接复制 `ntfs-3g` GPL 源码、注释、表实现、函数组织
- 代码按 clean-room 方式重写

建议校验手段：

- 同几何参数下，对比 `mkntfs` 输出镜像的 boot sector、MFT 前若干记录、`$Bitmap`、`$LogFile`
- 在 Windows 上执行挂载、浏览目录、创建文件、删除文件
- 执行 `chkdsk /scan`
- 执行 `fsutil fsinfo ntfsinfo <盘符>`
- 使用 `rust-cli` 挂载镜像，再通过 admin 观察文件系统状态

## 4. 最小可挂载 NTFS 3.1 的必要结构

第一版必须覆盖以下结构。

### 4.1 启动区

必须写：

- 主 boot sector
- boot sector 扩展区
- `$Boot` 所需保留区域
- 卷尾 backup boot sector

boot sector 关键字段至少包括：

- OEM ID: `NTFS    `
- `bytes_per_sector`
- `sectors_per_cluster`
- `hidden_sectors`
- `total_sectors`
- `mft_lcn`
- `mftmirr_lcn`
- `clusters_per_file_record_segment`
- `clusters_per_index_buffer`
- volume serial
- `0x55AA`

说明：

- 启动代码可以先放占位，不要求可引导
- 字段必须自洽，否则 Windows 会直接判卷损坏

### 4.2 MFT 与 MFTMirr

必须写：

- `$MFT`
- `$MFTMirr`
- `$MFT` 的数据区
- `$MFT::$BITMAP`

要求：

- MFT record 大小首版固定 `1024` 字节
- 所有 `FILE` record 都要有合法 header
- 所有多扇区 record 都要写 USA fixup
- `$MFTMirr` 至少镜像前 `4` 个 MFT record

### 4.3 最小元文件集合

首版至少构造 `0..11` 号记录：

| 记录号 | 名称 | 首版要求 |
| --- | --- | --- |
| 0 | `$MFT` | 必做 |
| 1 | `$MFTMirr` | 必做 |
| 2 | `$LogFile` | 必做 |
| 3 | `$Volume` | 必做 |
| 4 | `$AttrDef` | 必做 |
| 5 | `.` 根目录 | 必做 |
| 6 | `$Bitmap` | 必做 |
| 7 | `$Boot` | 必做 |
| 8 | `$BadClus` | 必做 |
| 9 | `$Secure` | 必做，先做最小结构 |
| 10 | `$UpCase` | 必做 |
| 11 | `$Extend` | 必做，首版可为空目录 |

`12..15` 处理策略：

- 作为保留记录处理
- 写成合法的空 `FILE` record
- 标记 `in use`
- 不承载实际功能文件

`16..23` 处理策略：

- 保持未使用

### 4.4 根目录与索引

必须写：

- 根目录 record
- 目录属性
- 最小 `$I30` 索引结构

目标：

- 卷挂载后可以正确列出空目录
- 后续在 Windows 中创建首个文件时不会立即触发结构错误

### 4.5 位图

必须维护两类位图：

- 卷簇位图 `$Bitmap`
- `$MFT::$BITMAP`

要求：

- 正确标记 boot、MFT、MFTMirr、LogFile、UpCase、AttrDef 等已占用簇
- 正确标记已占用 MFT 记录位
- 不能出现“记录声明已分配但位图未标记”的不一致

### 4.6 日志文件

必须做最小可用的 `$LogFile`：

- 不能直接全零
- 至少要有可被 Windows 接受的 restart page 和基础日志页布局
- 目标状态为 clean volume

### 4.7 其他必要系统文件

首版建议策略：

- `$AttrDef`：使用项目内静态表生成
- `$UpCase`：使用项目内静态表生成
- `$Volume`：写版本、卷名占位、状态信息
- `$BadClus`：先做空坏簇文件
- `$Secure`：先做最小可用结构
- `$Extend`：先建目录，子项延后

## 5. 内部实现分工

建议按下面的模块职责拆。

### 5.1 `plan.*`

负责：

- 从 `mkfs_layout` 派生 NTFS 专用布局
- 计算簇大小
- 计算 `$MFT` / `$MFTMirr` / `$LogFile` / `$Bitmap` / `$Boot` 的落点
- 规划首批系统文件占用簇

输出建议：

- `ntfs_plan`
- `bytes_per_cluster`
- `cluster_count`
- `mft_lcn`
- `mftmirr_lcn`
- `logfile_lcn`
- `bitmap_lcn`
- `boot_backup_lcn`

### 5.2 `record.*`

负责：

- `FILE` record header
- USA fixup
- attribute list 拼装基础能力
- record 尾部对齐

要求：

- 不让各系统文件各自重复手写 record 头

### 5.3 `attr.*`

负责：

- resident 属性构造
- non-resident 属性构造
- standard information
- file name
- data
- bitmap
- index root

### 5.4 `runlist.*`

负责：

- data run 编码
- 支持最小连续簇分配场景
- 第一版不追求复杂碎片分配

### 5.5 `mft.*`

负责：

- 构造 `0..15` 号记录
- 写入 `$MFT`
- 写入 `$MFTMirr`
- 初始化 `$MFT::$BITMAP`

### 5.6 `system_files.*`

负责：

- `$Volume`
- `$AttrDef`
- `$UpCase`
- `$Secure`
- `$Extend`
- `$BadClus`

### 5.7 `index.*`

负责：

- 根目录 record
- `$I30` 的 index root
- 最小目录项结构

### 5.8 `bitmap.*`

负责：

- 卷簇分配位图
- MFT 记录分配位图

### 5.9 `logfile.*`

负责：

- `$LogFile` 初始结构
- restart page
- 最小可接受日志页

### 5.10 `format.c`

负责：

- 串联整套写盘顺序
- 控制 quick format 只覆盖必要区域
- 最终刷盘

## 6. 建议的首版固定参数

为了先把卷做稳，第一版建议收紧参数：

- MFT record size：`1024`
- index buffer size：`4096`
- 默认簇大小：`4096`
- volume label：先空
- `$LogFile`：固定一个保守大小
- 最小支持镜像大小：建议先限制到 `>= 64 MiB`

说明：

- 不先把所有可变参数暴露出来
- 先做一套 Windows 可以稳定接受的固定组合
- 等基本挂载稳定后，再放开更细的簇大小和更小卷支持

## 7. 写盘顺序建议

建议顺序：

1. 根据 `mkfs_layout` 生成 `ntfs_plan`
2. 初始化 boot region 和 backup boot sector
3. 构造 `$MFT` 前 `0..15` 号记录
4. 写 `$MFT` 与 `$MFTMirr`
5. 写 `$Bitmap` 和 `$MFT::$BITMAP`
6. 写 `$LogFile`
7. 写 `$UpCase` / `$AttrDef` / `$Volume` / `$Secure` / `$BadClus` / `$Extend`
8. 回写 boot 中的最终字段
9. flush
10. 由现有 `fs` 层流程继续回写分区表

注意：

- 继续保持当前总流程：先格式化分区区域，再写分区表
- 不在 NTFS 模块内部处理 GPT / MBR

## 8. 分阶段待办

### P0. 目录收口

- 新建 `mkfs/fs/ntfs/`
- `mkfs/fs/ntfs.c` 改为薄入口
- `mkfs/fs/CMakeLists.txt` 引入 `ntfs/*.c`

### P1. 规划层

- 定义 `ntfs_plan`
- 固定首版参数
- 计算关键文件布局

### P2. 记录与属性基础设施

- FILE record header
- USA fixup
- resident / non-resident attr builder
- runlist 编码

### P3. 最小系统文件集合

- `$MFT`
- `$MFTMirr`
- `$Volume`
- `$AttrDef`
- 根目录
- `$Bitmap`
- `$Boot`
- `$BadClus`
- `$Secure`
- `$UpCase`
- `$Extend`
- `12..15` 保留记录

### P4. 日志与一致性

- `$LogFile` 最小 clean layout
- 位图一致性校验
- 记录号与引用号一致性

### P5. 验证

- 与 `mkntfs` 做样本对照
- Windows 挂载验证
- `chkdsk /scan`
- `fsutil fsinfo ntfsinfo`
- `rust-cli` 挂载镜像验证

## 9. 验收标准

第一版满足以下条件即可视为通过：

- `mkfs --fs ntfs --path <img> --new <MiB>` 能成功生成镜像
- Windows 10 / Windows 11 能直接挂载
- 打开卷根目录不报错
- 能创建、读取、删除一个普通小文件
- `chkdsk /scan` 不报结构错误
- `rust-cli` 能挂载镜像且 admin 观察正常

## 10. 风险点

- `$LogFile` 过于简化时，Windows 可能直接判卷异常
- `$Secure` 缺失或结构不合法，现代系统兼容性可能不稳定
- `$Bitmap` 与实际落盘簇不一致时，`chkdsk` 会立即报错
- USA fixup 只要有一处错误，整个卷通常就不可接受
- `MFTMirr`、boot 备份、record 编号、引用计数若不自洽，挂载成功率会很低

## 11. 结论

NTFS 不能按 FAT/exFAT 的方式只写少量表头完成。

对当前项目，正确路线是：

- 继续保留 `backend -> fs -> cmd` 主分层
- 在 `mkfs/fs/ntfs/` 内部再做一次 NTFS 细分模块化
- 目标先收口到最小可挂载 `NTFS 3.1`
- 以公开文档为依据，以 `ntfs-3g / mkntfs` 作为参考和验证标准

先把“能被现代 Windows 稳定接受的最小空卷”做出来，再谈更复杂的扩展元文件和参数放开。
