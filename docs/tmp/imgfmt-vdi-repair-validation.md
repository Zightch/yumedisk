# imgfmt VDI 修复验证样本草案

## 1. 目标要求

这一轮先不继续改代码，先把 `VDI` 修复验证样本的准备方案收清楚，后续按文档去做本地样本和人工联测。

目标固定为：

- 先用 `mkfs` 做一批小体积 `VDI` 基础样本
- 再人工制造一批 `VDI` 元数据错误
- 每种错误至少保留多份副本，分别用于：
  - `imgfmt` 打开与修复观察
  - `VirtualBox` 打开与可能的自修复观察
  - 原始损坏样本留档对照
  - 需要时追加旧版或别的实现对照
- 首轮重点覆盖当前 `imgfmt` 已实现的 safe repair 项：
  - `image uuid == 0`
  - `modify uuid == 0`
  - base disk 上 `link/parent uuid` 非零
  - `blocks_allocated` 与真实块表不一致
  - fixed `VDI` 的 `block map` 非恒等映射
- 同时准备少量“当前应拒绝、而不是自动修”的负样本，验证边界是否收得住

这一轮文档只定义样本准备和验证路径，不要求现在就落脚本或注入工具。

## 2. 当前现状

当前 `imgfmt` 的 `VDI` safe repair 能力，已经明确收成下面 5 项：

- `IMGFMT_VDI_REPAIR_IMAGE_UUID_IF_ZERO`
- `IMGFMT_VDI_REPAIR_MODIFY_UUID_IF_ZERO`
- `IMGFMT_VDI_REPAIR_CLEAR_BASE_LINKAGE`
- `IMGFMT_VDI_REPAIR_BLOCKS_ALLOCATED`
- `IMGFMT_VDI_REPAIR_FIXED_BLOCK_MAP`

同时要注意当前真实行为：

- `img_file_open(..., IMG_OPEN_FLAG_SAFE_REPAIR, ...)` 已经接入 `VDI` safe repair
- `imgfmt-tests` 的 `open vdi ...` 现在默认就是走这条路径
- 也就是说，损坏样本一旦被 `imgfmt-tests open vdi` 打开，文件元数据就可能当场被改写

这会直接影响测试方式：

- 不能只保留一份损坏样本
- 必须在第一次打开前就复制出多份副本
- 原始损坏样本必须只读保留，不能直接喂给任何自动修复路径

当前 `mkfs` 的能力边界也要明确：

- `mkfs` 现在可以通过 `.vdi` 后缀创建 `VDI`
- 但 `mkfs` 当前没有直接暴露 `type=fixed`、`block=`、`block_extra=` 这类参数
- 因此 `mkfs` 适合先产出首批 dynamic 小样本
- fixed `VDI` 样本后续要么通过 `imgfmt-tests` 创建，要么通过外部工具补

当前“应报错拒绝”的错误边界也已经比较明确：

- 块表项越界
- 块表项重复引用同一物理块
- 宿主文件被截断，已分配块区域不完整
- `offset_bmap` / `offset_data` / `blocks_in_image` 等关键布局字段不自洽

这些错误当前更适合作为“拒绝样本”，不应提前写成“会自动修复”。

## 3. 工作内容

### 3.1 样本目录规划

后续本地样本建议统一放在临时目录，例如：

```text
.tmp-vdi-repair-lab/
  clean/
  broken-src/
  for-imgfmt/
  for-virtualbox/
  for-legacy/
  notes/
```

约定如下：

- `clean/` 放干净基础样本
- `broken-src/` 放人工造错后的原始损坏样本，只读留档
- `for-imgfmt/` 放专门给 `imgfmt` / `imgfmt-tests` 打开的副本
- `for-virtualbox/` 放专门给 `VirtualBox` 打开的副本
- `for-legacy/` 预留给旧版实现、别的工具或后续对照
- `notes/` 记录每个样本的造错方式、偏移、修改前后摘要

建议文件名固定为：

```text
<base>.<fault>.<group>.vdi
```

例如：

- `dyn-64m-fat16-data.zero-image-uuid.src.vdi`
- `dyn-64m-fat16-data.zero-image-uuid.imgfmt.vdi`
- `dyn-64m-fat16-data.zero-image-uuid.vbox.vdi`
- `dyn-64m-fat16-data.zero-image-uuid.legacy.vdi`

### 3.2 基础样本分组

首批基础样本建议至少准备下面几类：

- `dyn-64m-fat16-empty.good.vdi`
  - 用 `mkfs` 新建 64 MiB、FAT16、未额外写入 guest 文件的 dynamic `VDI`
- `dyn-64m-fat16-data.good.vdi`
  - 在 `VirtualBox` 中挂载后，额外写入几个小文件和至少一个跨多个块的大文件
- `dyn-64m-fat16-data-copy.good.vdi`
  - 作为后续集中造错的母本

如果后续要覆盖 fixed `VDI` 的 `block map` 修复，再补一批 fixed 样本：

- `fixed-64m-fat16-empty.good.vdi`
- `fixed-64m-fat16-data.good.vdi`

fixed 样本不是这一轮 `mkfs` 首批样本的阻塞项，因为当前 `mkfs` CLI 还没直接暴露 fixed 创建参数。

### 3.3 手工造错的关键位点

当前 `VDI` pre-header 固定 72 字节，下面表里的“header 内偏移”都要再加 72，才能得到文件绝对偏移。

| 字段 | header 内偏移 | 文件绝对偏移 | 说明 |
| --- | ---: | ---: | --- |
| `image_type` | `4` | `76` | `1=dynamic`, `2=fixed` |
| `offset_bmap` | `268` | `340` | 块表起始绝对偏移由这个字段决定 |
| `offset_data` | `272` | `344` | 数据区起始绝对偏移由这个字段决定 |
| `disk_size` | `296` | `368` | 逻辑盘大小 |
| `block_size` | `304` | `376` | 单块逻辑大小 |
| `block_extra` | `308` | `380` | 每块附加区域 |
| `blocks_in_image` | `312` | `384` | 总逻辑块数 |
| `blocks_allocated` | `316` | `388` | 已分配块数 |
| `uuid_image` | `320` | `392` | 16 字节 |
| `uuid_modify` | `336` | `408` | 16 字节 |
| `uuid_link` | `352` | `424` | 16 字节 |
| `uuid_parent` | `368` | `440` | 16 字节 |

块表项的人工修改规则：

- 块表从 `offset_bmap` 开始
- 每个块表项 4 字节，小端
- 第 `i` 项位于：

```text
offset_bmap + i * 4
```

对 fixed `VDI`，当前预期恒等关系是：

```text
block_map[i] == i
```

### 3.4 首轮正样本矩阵

首轮优先准备下面这些“应可修复”样本：

| 样本 | 基础母本 | 造错方式 | 当前 `imgfmt` 预期 | `VirtualBox` 观察点 |
| --- | --- | --- | --- | --- |
| `zero-image-uuid` | dynamic data | 把 `uuid_image` 16 字节清零 | open 时自动补新 `image uuid` | 是否可正常挂载；是否改写文件 |
| `zero-modify-uuid` | dynamic data | 把 `uuid_modify` 16 字节清零 | open 时自动补新 `modify uuid` | 是否可正常挂载；是否改写文件 |
| `base-linkage-dirty` | dynamic data | base 盘上强行写入非零 `link/parent uuid` | open 时清空 `link/parent uuid` | 是否忽略、拒绝或改写 |
| `wrong-blocks-allocated-low` | dynamic data | 把 `blocks_allocated` 改小 | open 时按真实块表重算 | 是否拒绝；是否改写 |
| `wrong-blocks-allocated-high` | dynamic data | 把 `blocks_allocated` 改大 | open 时按真实块表重算 | 是否拒绝；是否改写 |
| `multi-safe-repair` | dynamic data | 同时做 `zero image + zero modify + wrong allocated` | 一次 open 内完成多项 safe repair | 是否出现部分修、部分拒绝 |

如果补 fixed 样本，再加：

| 样本 | 基础母本 | 造错方式 | 当前 `imgfmt` 预期 | `VirtualBox` 观察点 |
| --- | --- | --- | --- | --- |
| `fixed-block-map-dirty` | fixed data | 把若干块表项改成非恒等值 | open 时重写为恒等块表 | 是否拒绝；是否改写 |
| `fixed-map-plus-allocated-dirty` | fixed data | 同时改乱块表和 `blocks_allocated` | open 时一并修复 | 是否拒绝；是否改写 |

### 3.5 首轮负样本矩阵

下面这些更适合作为“应拒绝”的边界样本：

| 样本 | 基础母本 | 造错方式 | 当前 `imgfmt` 预期 | 价值 |
| --- | --- | --- | --- | --- |
| `dup-block-entry` | dynamic data | 两个逻辑块指向同一物理块 | `layout-error` / 打开失败 | 验证不会高风险猜修 |
| `out-of-range-block-entry` | dynamic data | 块表项写成 `>= blocks_in_image` 的值 | `layout-error` / 打开失败 | 验证越界直接拒绝 |
| `truncated-host` | dynamic data | 裁掉宿主文件尾部，破坏已分配块数据区 | `layout-error` / 打开失败 | 验证不会瞎补数据 |
| `offset-layout-dirty` | dynamic data | 改坏 `offset_bmap` 或 `offset_data` | `layout-error` / 打开失败 | 验证布局闸口生效 |

这一组的目标不是让 `VirtualBox` 或 `imgfmt` 一定修好，而是验证：

- 遇到高风险或不可推断的坏图时，当前实现应明确拒绝
- 不能因为“想帮忙修”而把原始数据进一步破坏

### 3.6 样本制作顺序

后续实际制作时建议按下面顺序走：

1. 用 `mkfs` 先做 dynamic 干净样本
2. 用 `VirtualBox` 对其中一份写入少量文件和大文件，形成 `data` 母本
3. 对 `data` 母本做文件级复制，得到多份待造错副本
4. 只在 `broken-src/` 里人工改 header / block map
5. 对每个损坏样本立即复制出：
   - `for-imgfmt`
   - `for-virtualbox`
   - `for-legacy`
6. 原始损坏样本之后不再直接打开，只拿来做十六进制和元数据对照

### 3.7 观察记录项

每个样本后续至少记录这些结果：

- 修改前后的文件大小
- 修改前后的 `uuid_image / uuid_modify / uuid_link / uuid_parent`
- 修改前后的 `blocks_allocated`
- `VirtualBox` 是否能挂载、是否报错、是否改写原文件
- `imgfmt-tests` 是否能 `open vdi`
- `imgfmt-tests` 打开后再看 `vdi-info` / `vdi-uuid-show` 的结果
- FAT16、目录项、文件内容是否仍可读

这里还要特别注明当前 `imgfmt-tests` 的限制：

- `open vdi` 本身就会触发 safe repair
- 所以它更适合验证“打开阶段修复结果”
- 不适合拿来观察“纯只读 detect、但不写回”的状态

如果后续要精确区分“检测”和“修复提交”两个阶段，再考虑补一个不带 `SAFE_REPAIR` 的打开路径；这一轮先不做。

## 4. 开发原则约束

- 样本规划要遵守单一真实来源原则：文件格式级修复能力以 `imgfmt` 为唯一事实源，不把 `UUID`、块表、自修规则散到 `mkfs` 上层判断。
- 样本规划要遵守边界闸口原则：把“可安全自动修”和“必须直接拒绝”分成两组，不混写。
- 样本规划要遵守删除优先原则：先做最有价值的 dynamic 正负样本，不为暂时用不到的花哨坏图提前堆太多变体。
- 样本规划要遵守测试覆盖原则：每一种 safe repair 都至少有一个单项样本，另外再有一个多项叠加样本。
- 样本规划要遵守文档跟随实现原则：文档里只写当前代码已经明确支持或明确拒绝的能力，不把未来可能修的项目提前写成现状。
- 这一轮样本目录默认是本地临时资产，不作为正式仓库二进制测试集提交；如果后续要长期沉淀，优先沉淀生成脚本和注入步骤，而不是直接提交一批二进制镜像。
