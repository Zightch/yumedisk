# VDI

## 1. 定位

`VDI` 是 `imgfmt` 第一批正式落地的真实镜像格式之一。

当前 `imgfmt` 对 `VDI` 的定位固定为：

- 单文件 `VDI`
- base disk
- `file` 层实现
- 通过统一 `img_file_open(...)` 进入
- 由 `imgfmt` 自己负责格式识别、格式加载、格式检查和安全修复

当前可以认为 `VDI` 已进入基本闭环状态：

- `mkfs` 可以新建并格式化 `VDI`
- `VirtualBox` 可以挂载并写入干净 `VDI`
- `imgfmt-tests` 可以重新打开并读取 `VDI`
- `imgfmt` 已具备首批安全修复能力和明确拒绝边界

## 2. 当前范围

当前已支持：

- dynamic `VDI`
- fixed `VDI`
- 按头部真实 `block size` 读写
- `block_extra == 0`
- `block_extra != 0`
- 新文件自动创建和初始化
- UUID 读取、设置和重生
- safe repair
- dynamic 盘 `discard`
- dynamic 盘 `compact`

当前明确不做：

- 父盘链
- 快照链
- diff disk
- 多文件 extent
- split disk
- 高风险坏图猜修

## 3. 格式语义

当前 `VDI` 文件结构按下面的固定理解处理：

```text
pre-header -> header -> block map -> data area
```

关键语义固定为：

- signature: `0xbeda107f`
- `image_type`
  - `1 = dynamic`
  - `2 = fixed`
- block map entry
  - `0xffffffff` 表示未分配
  - `0xfffffffe` 表示 discard/zero 语义
  - 小于 `0xfffffffe` 的值表示已分配物理块号

当前读写模型固定为：

- `read_at`
  - 未分配块返回零
  - 已分配块按块映射读取
- `write_at`
  - 已分配块直接写
  - 未分配块先分配新块再写
- `fill_range`
  - 复用同一套块语义
- fixed `VDI`
  - 当前要求块表保持恒等映射
  - 即 `block_map[i] == i`

## 4. 当前能力

当前 `VDI` 已落地的能力包括：

- 打开已有 `VDI`
- 创建空宿主文件上的新 `VDI`
- 任意偏移读写
- 任意范围填充
- flush
- 关闭
- 查询 `VDI` 头信息
- UUID 管理
- 检查与安全修复
- discard
- compact

当前公开使用口径固定为：

- 上层统一通过 `img_file_open(...)` 打开
- `IMG_FORMAT_VDI` 的专项创建参数走 `imgfmt_vdi_file_options`
- `VDI` 的专项管理能力走 `include/imgfmt` 下的 `VDI` 扩展接口

## 5. 创建默认值

当前 `VDI` 创建时，真正有默认值意义的参数固定为：

| 参数 | 当前默认值 |
| --- | --- |
| `image_type` | `dynamic` |
| `block_size` | `1048576` 字节，也就是 `1 MiB` |
| `block_extra` | `0` |
| `sector_size` | `512` |
| `data_alignment` | `1048576` 字节，也就是 `1 MiB` |
| `header_size` | `400` |
| `pre-header size` | `72` |
| `version` | `0x00010001` |
| `signature` | `0xBEDA107F` |
| `image_flags` | `0` |

当前 UUID 默认初始化规则固定为：

- `image_uuid`：自动生成
- `modify_uuid`：自动生成
- `link_uuid`：全 0
- `parent_uuid`：全 0

当前几个关键派生值不是写死默认，而是按布局公式自动计算：

- `blocks_in_image = ceil(disk_size / block_size)`
- `blocks_allocated`
  - `dynamic` 初始为 `0`
  - `fixed` 初始为 `blocks_in_image`
- `offset_bmap`
  - 当前按 `1 MiB` 对齐计算
  - 实际上通常会从 `72 + 400` 向上对齐到 `1 MiB`
- `offset_data`
  - 在 `offset_bmap + block_map_bytes` 基础上，再按 `1 MiB` 对齐
- 初始宿主文件大小
  - `dynamic` 初始只扩到 `offset_data`
  - `fixed` 初始直接扩到完整数据区末尾

当前创建约束也要一起明确：

- `disk_size` 必须显式给出，没有默认值
- `disk_size` 必须按 `512` 字节对齐
- `block_size` 必须是 2 的幂
- `block_extra` 如果非 0，也必须是 2 的幂

因此，如果上层现在不传任何 `VDI` 专项创建参数，只给出目标大小，那么当前实际得到的是：

- 一个 `dynamic VDI`
- `block_size = 1 MiB`
- `block_extra = 0`
- `sector_size = 512`
- `offset_bmap` / `offset_data` 按 `1 MiB` 对齐自动计算

## 6. Safe Repair

当前 `VDI` safe repair 已接入统一打开路径：

- `img_file_open(..., IMG_OPEN_FLAG_SAFE_REPAIR, ...)`

当前已明确收口的 safe repair 项包括：

- `IMGFMT_VDI_REPAIR_IMAGE_UUID_IF_ZERO`
- `IMGFMT_VDI_REPAIR_MODIFY_UUID_IF_ZERO`
- `IMGFMT_VDI_REPAIR_CLEAR_BASE_LINKAGE`
- `IMGFMT_VDI_REPAIR_BLOCKS_ALLOCATED`
- `IMGFMT_VDI_REPAIR_FIXED_BLOCK_MAP`

当前修复口径固定为：

- 只修可安全确定的元数据错误
- 先检查，再修复，再写回
- 无法安全推断时直接拒绝
- 不为了“尽量打开”而做高风险猜修

### 6.1 当前已验证可自动修复

| 项目 | 当前打开行为 |
| --- | --- |
| `image uuid == 0` | `open` 可成功，自动补新 `image uuid` |
| `modify uuid == 0` | `open` 可成功，自动补新 `modify uuid` |
| base 盘 `link/parent uuid` 非零 | `open` 可成功，自动清空 base linkage |
| fixed `VDI` 块表非恒等映射 | `open` 可成功，自动重写为恒等块表 |

### 6.2 当前已确认的打开闸口缺口

`IMGFMT_VDI_REPAIR_BLOCKS_ALLOCATED` 这个 repair API 已存在，但当前统一打开路径还有一个前置闸口缺口：

- 当前会先经过 `load_block_map -> rebuild_allocation_state`
- 如果 `blocks_allocated` 与真实块表不一致
- 会在进入 safe repair 之前先失败

因此当前下面这些情形都还不能算“open 即可自动修复”：

- `blocks_allocated` 偏小
- `blocks_allocated` 偏大
- `blocks_allocated` 错误叠加其他 safe repair 项
- fixed `block map` 错误再叠加 `blocks_allocated` 错误

这些情形当前应视为：

- 已声明 repair 方向
- 但统一打开闸口尚未放行到 repair 阶段

### 6.3 当前明确拒绝的高风险坏图

下面这些情形当前应直接拒绝，而不是自动修：

- 块表项越界
- 多个逻辑块指向同一物理块
- 宿主文件被截断，已分配块区域不完整
- `offset_bmap` / `offset_data` / `blocks_in_image` 等关键布局字段不自洽

这类错误的共同口径是：

- 当前无法安全推断真实数据意图
- 一旦猜修，风险高于直接拒绝

## 7. 当前验证结论

当前 `VDI` 已完成的验证结论包括：

- `mkfs` 可新建并格式化 `VDI`
- `imgfmt-tests` 可重新打开并读取 `VDI`
- 首轮 safe repair 正样本已验证通过：
  - `zero-image-uuid`
  - `zero-modify-uuid`
  - `base-linkage-dirty`
  - `fixed-block-map-dirty`
- 首轮高风险坏图样本已验证为拒绝打开：
  - `dup-block-entry`
  - `out-of-range-block-entry`
  - `truncated-host`
  - `offset-layout-dirty`
- `blocks_allocated` 相关样本当前统一表现为打开前闸口失败，而不是 repair 成功

当前人工工具侧观察还应固定为：

- `VirtualBox`
  - 当前应视为严格消费者
  - 对受损 `VDI` 直接打开失败
  - 适合验证“修复后是否重新被严格消费者接受”
- `DiskGenius`
  - 当前疑似具备一定的内存态容错读取能力
  - 但不能直接等价为“已对原文件完成落盘修复”

因此当前验证分工固定为：

- `imgfmt`
  - 负责显式安全修复
- `VirtualBox`
  - 负责严格消费验证
- `DiskGenius`
  - 只作为容错读取观察参考

## 8. 当前状态

当前 `VDI` 可以按“基本闭环已达成”理解，但边界也要明确：

- 基础创建、打开、读写、flush、UUID、discard、compact 已打通
- dynamic/fixed 两条主路径已打通
- safe repair 首批能力已落地
- 高风险坏图拒绝边界已明确

当前仍未进入“完全收口”的点主要是：

- `blocks_allocated` 相关 safe repair 还存在统一打开闸口缺口
- 父盘链、快照链、多文件等非当前范围能力仍未接入

在当前范围内，`VDI` 已经可以作为 `imgfmt` 第一批正式格式进入稳定使用和后续增量迭代阶段。
