# VDI 插件

## 1. 定位

`yumedisk-img.vdi` 是 `mkfs` 的第一方格式插件，在 Windows 上产出 `yumedisk-img.vdi.dll`，在 Linux 上产出 `yumedisk-img.vdi.so`。

- 插件声明 `.vdi` 扩展名，供 `--format vdi` 和 `AUTO` 使用
- 插件自己打开、读写、截断和关闭 VDI 宿主文件
- 对上只暴露公开 `img_io`，不把 VDI 头、块表或 `FILE*` 交给 `mkfs`
- VDI 专项能力（信息、UUID、修复、discard、compact）只在插件内部和插件测试中使用，不进入公开 SDK，也不被 `yumedisk-mkfs` 链接

插件源码在 `mkfs/formats/vdi/`，只依赖公开 SDK 头、C11 标准库和 `mkfs/formats/common/` 的私有薄封装。

## 2. 当前范围

已支持：

- dynamic VDI
- fixed VDI
- 按头部实际 block size 读写
- `block_extra == 0` 和 `block_extra != 0`
- 创建新文件和打开已有文件
- journal 恢复
- UUID 读取、设置、清零和重生
- safe repair
- dynamic 盘 `discard` 和 `compact`
- dynamic / fixed 盘逻辑容量 `resize`

当前不做：

- 父盘链、快照链、diff disk
- 多文件 extent、split disk
- 高风险坏图猜修

## 3. 格式语义

文件结构按下面的顺序处理：

```text
pre-header -> header -> block map -> data area
```

关键字段：

- signature：`0xbeda107f`
- `image_type`：`1 = dynamic`，`2 = fixed`
- block map entry：`0xffffffff` 表示未分配，`0xfffffffe` 表示 discard/zero 语义，小于 `0xfffffffe` 的值表示已分配物理块号
- fixed 盘要求块表保持恒等映射 `block_map[i] == i`

读写模型：

- 未分配逻辑块读取返回零
- 写入未分配逻辑块时先分配物理块再写入
- `fill_range` 复用同一套块语义
- 动态盘按需扩展宿主文件；`flush` 写回 pre-header、header 和块表后提交持久化屏障

## 4. 创建默认值

通过公开插件入口创建 VDI 时，只传入新建逻辑盘容量，其余参数取默认值：

| 参数 | 默认值 |
| --- | --- |
| `image_type` | `dynamic` |
| `block_size` | `1048576` 字节 |
| `block_extra` | `0` |
| `sector_size` | `512` |
| `data_alignment` | `1048576` 字节 |
| `header_size` | `400` |
| pre-header size | `72` |
| version | `0x00010001` |
| signature | `0xBEDA107F` |
| `image_flags` | `0` |

派生值按布局公式计算：

- `blocks_in_image = ceil(disk_size / block_size)`
- `blocks_allocated`：dynamic 初始为 `0`，fixed 初始为 `blocks_in_image`
- `offset_bmap`：`72 + 400` 向上对齐到 `1 MiB`
- `offset_data`：`offset_bmap + block_map_bytes` 向上对齐到 `1 MiB`
- 初始宿主文件大小：dynamic 到 `offset_data`，fixed 到数据区末尾

创建约束：

- `disk_size` 必须非零并按 `512` 字节对齐
- `block_size` 必须是 2 的幂
- `block_extra` 非零时也必须是 2 的幂
- VDI 只暴露 512 字节逻辑扇区；公开 `open` 收到非 `0` 且非 `512` 的 `sector_size` 时返回 `UNSUPPORTED`，不创建或修改镜像文件

fixed 盘、自定义 block size 和 `block_extra` 通过插件内部创建接口供测试使用，不进入公开打开参数。

## 5. Safe Repair

插件在公开打开参数带 `IMG_OPEN_FLAG_SAFE_REPAIR` 时，打开完成后按 `VDI_REPAIR_ALL_SAFE` 执行一次检查修复；修复失败时关闭已打开文件并返回错误。

已确定的修复项：

- `VDI_REPAIR_IMAGE_UUID_IF_ZERO`
- `VDI_REPAIR_MODIFY_UUID_IF_ZERO`
- `VDI_REPAIR_CLEAR_BASE_LINKAGE`
- `VDI_REPAIR_BLOCKS_ALLOCATED`
- `VDI_REPAIR_FIXED_BLOCK_MAP`

修复约定：

- 只修可安全确定的元数据错误
- 先检查，再修复，再写回
- 无法安全推断时直接拒绝，不猜修

已验证的打开行为：

| 项目 | 打开行为 |
| --- | --- |
| `image uuid == 0` | 自动补新 image uuid |
| `modify uuid == 0` | 自动补新 modify uuid |
| base 盘 `link/parent uuid` 非零 | 自动清空 base linkage |
| fixed 盘块表非恒等映射 | 自动重写为恒等块表 |

已知检查缺口：

`blocks_allocated` 与实际块表不一致时，打开流程先在 `load_block_map -> rebuild_allocation_state` 失败，无法进入 safe repair 阶段。这类镜像当前返回 `LAYOUT_ERROR`，不是自动修复。

以下高风险坏图直接拒绝：

- 块表项越界
- 多个逻辑块指向同一物理块
- 宿主文件被截断，已分配块区域缺失
- `offset_bmap`、`offset_data`、`blocks_in_image` 等布局字段不自洽

## 6. 逻辑容量调整

`img_io_resize` 修改 `header.disk_size` 并同步更新头信息、块表、已分配计数和宿主文件：

- dynamic 盘扩容：增加未分配逻辑块，新增区间读零，不立即分配物理块
- dynamic 盘缩容：丢弃尾部逻辑块，释放对应物理块；保留块如果指向新块数范围外的物理块，会先复制到空闲物理块再提交新块表；宿主文件截断到新的数据区末尾
- fixed 盘扩容：扩展宿主文件并清零新增物理块，块表和已分配计数同步扩展
- fixed 盘缩容：截断宿主文件，块表和已分配计数同步收缩
- 目标容量必须非零并按 `512` 字节对齐
- 目标容量计算出的 `offset_bmap` 或 `offset_data` 与当前布局不同时返回 `UNSUPPORTED`，不移动数据区
- 约束检查失败时返回错误，逻辑容量和已有数据保持不变

## 7. Journal 恢复

dynamic 盘的 `discard` 和 `compact` 使用追加在宿主文件末尾的 journal。打开已有盘时先校验并恢复 journal，再加载块表；无法确认的 journal 返回 `LAYOUT_ERROR`，不修改宿主文件。journal 记录格式和崩溃窗口语义保留在原实现中，测试覆盖：

- 未提交尾部扩展截回块表末尾
- 完整 journal 前滚并清除尾部
- start marker / apply marker 半写回滚
- journal CRC 损坏拒绝打开且不截断文件
- 块表重复项拒绝打开且不截断文件

## 8. 验证

构建、测试和 VDI 样本验证记录见 [VDI 验证记录](../../validation/vdi-verification.md)。
