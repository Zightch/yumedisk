# imgfmt VDI 实现草案

## 1. 目标

`VDI` 是 `imgfmt` 第一批正式格式里优先落地的对象之一。

当前阶段已落地：

- 单文件
- base disk
- dynamic
- fixed
- 按头部真实 `block size` 读写
- `block_extra == 0` 与 `block_extra != 0`
- 新文件自动创建
- `pre-header + VDIHEADER1PLUS + block map + data` 布局
- UUID 读取 / 设置 / 重生
- 严格检查与安全修复
- dynamic 盘 `discard`
- dynamic 盘 `compact/shrink`

仍明确不做：

- 不做父盘链
- 不做快照链
- 不做多文件 extent

## 2. 资料结论

### 2.1 官方资料

VirtualBox 官方是开源的，`VDI` 的实现代码就在官方源码树里：

- [`VDICore.h`](https://github.com/VirtualBox/virtualbox/blob/main/src/VBox/Storage/VDICore.h)
- [`VDI.cpp`](https://github.com/VirtualBox/virtualbox/blob/main/src/VBox/Storage/VDI.cpp)

当前仓库里也已经下载了一份本地镜像，后续可直接本地检索和对照：

- [VDICore.h](/C:/Users/Zightch/Desktop/driver/.tmp-vdi-src/virtualbox/src/VBox/Storage/VDICore.h)
- [VDI.cpp](/C:/Users/Zightch/Desktop/driver/.tmp-vdi-src/virtualbox/src/VBox/Storage/VDI.cpp)
- [qemu vdi.c](/C:/Users/Zightch/Desktop/driver/.tmp-vdi-src/qemu/block/vdi.c)

官方手册还确认了几个边界：

- `VBoxManage convertfromraw` 支持输出 `VDI`
- `VBoxManage modifymedium --compact` 目前只对 `VDI` 生效
- 直接复制镜像文件会引发 UUID 冲突，官方建议走克隆或更新媒体信息

参考：

- [VBoxManage](https://docs.oracle.com/en/virtualization/virtualbox/7.0/user/vboxmanage.html)
- [Known Limitations](https://docs.oracle.com/en/virtualization/virtualbox/7.0/user/KnownIssues.html)
- [Storage](https://docs.oracle.com/en/virtualization/virtualbox/7.0/user/storage.html)

### 2.2 社区常见坑

中文社区里高频问题基本集中在：

- 复制 `.vdi` 后 UUID 冲突
- 压缩前需要先在 guest 内清理/置零空闲区
- 迁移/挂载时要注意不要直接靠文件管理器改位置

可作为问题线索的 CSDN 文章：

- [如何修改VirtualBox虚拟机VDI文件的UUID](https://blog.csdn.net/u010865136/article/details/50961375)
- [vBox导入vdi文件uuid报错的解决办法](https://blog.csdn.net/jameslan520/article/details/118049746)
- [VirtualBox压缩VDI文件VDI文件瘦身方法（cenos7）](https://blog.csdn.net/mr__bai/article/details/129147223)

结论：

- 官方源码足够作为一手实现依据
- 没有找到独立的 VDI 官方示例程序页，源码本身就是参考实现

## 3. 格式理解

`VDI` 可按下面的文件结构理解：

```text
pre-header -> header -> block map -> data area
```

核心标志与语义：

- signature: `0xbeda107f`
- image type: `dynamic / fixed / diff`
- block map entry:
  - `0xffffffff` 表示 never-allocated
  - `0xfffffffe` 表示 discarded / zero-filled
  - 小于 `0xfffffffe` 的值表示已分配块编号

实现上优先按以下模型收口：

- `read_at` 遇到未分配块返回零
- `write_at` 遇到未分配块先分配块再写
- `fill_range` 走同一套块语义

## 4. 首版范围

### 4.1 做什么

- 解析 `VDI` 头部
- 解析 `VDI` pre-header
- 解析块映射表
- 支持动态盘读写
- 支持固定盘读写
- 支持按头部真实 block size 读写
- 支持 `block_extra` 数据偏移
- 支持按块分配
- 支持 flush
- 支持创建后直接给 VirtualBox 识别
- 支持 UUID 管理
- 支持 safe repair
- 支持 compact / shrink / discard

### 4.2 不做什么

- 父盘链
- 快照链
- 多 extent
- split disk
- stream optimized
- 自动修复“跨文件 UUID 冲突”
- 高风险损坏自动修复

## 5. 数据模型

建议按下面几组信息保存：

- 文件级 header
- 当前 disk size
- block size
- block map
- 已分配块数
- image UUID / snapshot UUID / link UUID

建议优先支持：

- 读取时按头部真实 `block size` 解析
- 创建时默认使用兼容布局
- 头部与块表都按官方对齐习惯处理

## 6. 读写逻辑

### 6.1 读

- 计算逻辑偏移落在哪个 block
- 读 block map
- 若 block 未分配，直接补零
- 若 block 已分配，按 `offset_data + block_index * block_size` 读取

### 6.2 写

- 若目标 block 已存在，直接写
- 若目标 block 未分配，先分配新 block
- 需要时先把宿主文件尾部扩到能容纳新 block
- 再更新 block map 和分配计数

### 6.3 flush

- 先落 block map / header
- 再 flush 宿主 `io`

## 7. 风险点

- UUID 不能照抄
- 动态盘的块表状态要和“零块/未分配”区分清楚
- 只做单文件后，快照链类 VDI 必须明确拒绝
- shrink / compact 不能偷做成“帮上层搬数据”
- repair 只能做安全可解释修复，不能擅自猜测高风险坏图的真实数据意图

## 8. 结论

`VDI` 适合作为 `imgfmt` 的第一批真实格式实现：

- 结构够简单
- 官方源码完整
- 官方文档和社区踩坑都比较集中
- 适合先打通 `img_io` + `file` 的真实链路
