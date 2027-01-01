# VDI 插件

## 1. 定位

`yumedisk-img.vdi` 是 `mkfs` 的第一方格式插件，在 Windows 上产出 `yumedisk-img.vdi.dll`，在 Linux 上产出 `yumedisk-img.vdi.so`。

- 插件声明 `.vdi` 扩展名，供 `--format vdi` 和 `AUTO` 使用
- 插件自己打开、读写、截断和关闭 VDI 宿主文件
- 对上只暴露公开 `img_instance` 与其嵌入 `byteio`，不把 VDI 头、块表或 `FILE*` 交给 `mkfs`
- VDI 专项能力（信息、UUID、修复、discard、compact、父子盘链）只在插件内部和插件测试中使用，不进入公开 SDK，也不被 `yumedisk-mkfs` 链接

插件源码在 `mkfs/formats/vdi/`。文件操作复用 `mkfs/formats/common/`；生成 UUID 优先使用系统随机源（Windows 使用 BCrypt，Linux 使用 `getrandom`）。

## 2. 当前范围

已支持：

- `NORMAL` 动态基础盘、`FIXED` 固定基础盘和 `DIFF` 差分子盘；`UNDO` 返回 `UNSUPPORTED`
- 打开 VDI 1.1（头大小 384）和 VDI 1.1+（头大小 400）镜像
- 打开 `offset_bmap` / `offset_data` 按 512 字节对齐的合法布局，不要求 1 MiB 对齐；兼容 QEMU 生成的 `offset_bmap = 0x200` 布局
- 按头部实际 block size 读写；打开支持 128 KiB 到 128 MiB 的 2 的幂块大小，新建支持 512 KiB 到 8 MiB
- `block_extra == 0` 和 `block_extra != 0`
- 创建新文件和打开已有文件
- 父盘链：同目录扫描父盘、多级链、多个子盘共用父盘、写时复制、父盘只读、关闭释放整条链
- journal 检测与恢复：普通打开零写入并上报状态，可写 `SAFE_REPAIR` 执行恢复（`NORMAL` 和 `DIFF`）
- UUID 读取、设置、清零和重生
- safe repair 检查/修复单一路径与 `img_open_result` 状态回报
- `NORMAL` 和 `DIFF` 盘 `discard` 和 `compact`
- `NORMAL` / `FIXED` 盘逻辑容量 `resize`；`DIFF` 盘容量变化返回 `UNSUPPORTED`

当前不做：

- `UNDO` 镜像类型
- Split2G 或多文件 extent：VDI 标准没有 Split2G，多文件只指父子盘链；需要单盘多 extent 时使用 VMDK
- 在文件系统目录树中递归搜索父盘
- 高风险坏图猜修

## 3. 格式语义

文件结构按下面的顺序处理：

```text
pre-header -> header -> block map -> data area
```

关键字段：

- signature：`0xbeda107f`
- `image_type`：`1 = NORMAL`（动态基础盘），`2 = FIXED`（固定基础盘），`3 = UNDO`（返回 `UNSUPPORTED`），`4 = DIFF`（差分子盘）
- 四个 UUID 字段按 VirtualBox VDI 标准偏移解释：

| 偏移 | 字段 | 语义 |
| --- | --- | --- |
| 320 | `uuidCreate` | 当前镜像 UUID |
| 336 | `uuidModify` | 当前镜像修改 UUID |
| 352 | `uuidLinkage` | 父镜像的 `uuidCreate` |
| 368 | `uuidParentModify` | 父镜像的 `uuidModify`；为零时父盘只按 `uuidCreate` 匹配 |

- block map entry：`0xffffffff` 表示 `FREE`，`0xfffffffe` 表示 `ZERO`，小于 `0xfffffffe` 的值表示已分配物理块号；其他取值按布局错误拒绝
- fixed 盘要求 `blocks_allocated == blocks_in_image`，块表在创建和修复后保持恒等映射 `block_map[i] == i`

打开已有镜像时的布局校验：

- pre-header 的 signature 为 `0xbeda107f`，version 为 `0x00010001`
- `header_size` 为 `384` 或 `400`
- `sector_size` 为 `512`；400 字节头中的 `lchs_sector_size` 非零时也必须是 `512`
- `disk_size` 非零且按 `512` 字节对齐
- `block_size` 是 `131072`（128 KiB）到 `134217728`（128 MiB）之间的 2 的幂（打开已有镜像范围）；新建镜像限制为 `524288`（512 KiB）到 `8388608`（8 MiB）
- `block_extra` 为 `0`，或者是 2 的幂且不大于 `block_size`
- `blocks_in_image == ceil(disk_size / block_size)`，`blocks_allocated <= blocks_in_image`
- `offset_bmap >= 72 + header_size` 且按 `512` 字节对齐
- `offset_data` 按 `512` 字节对齐，且不小于 `offset_bmap + block_map_bytes`
- 宿主文件大小覆盖 `offset_data` 和块表描述的数据区范围
- 块表项不越界、不重复；`blocks_allocated` 与实际已分配项数一致

读写模型：

- `NORMAL` 盘：`FREE` 和 `ZERO` 都读零；写 `FREE` 块时，整块写零把块表项设为 `ZERO` 而不分配物理块，部分写零不分配物理块，写入非零数据时分配物理块
- `DIFF` 盘：已分配块读子盘，`ZERO` 块读零，`FREE` 块递归读取父盘
- `DIFF` 盘写入 `FREE` 块时执行写时复制：
  - 整块写零：块表项设为 `ZERO`，不分配物理块
  - 整块写非零：分配新块并写入，不复制父盘
  - 部分写或部分 `fill_range`：分配新块，先复制父盘对应块（父盘无数据时补零），再写入修改部分
- 写入 `ZERO` 块时，整块写零保持 `ZERO`，部分写零不分配，写入非零数据时分配零初始化块再写入
- 父盘始终以只读方式打开，子盘的写入、discard、compact 和 repair 不修改父盘文件
- `fill_range` 复用同一套块语义
- `flush` 写回 pre-header、header 和块表后提交持久化屏障

### 3.1 父盘链

VDI 文件不保存父盘路径。打开 `DIFF` 盘时，插件只扫描子盘所在目录的 `.vdi` 文件，读取候选文件的头部并按下面的规则匹配：

- 候选文件的 `uuidCreate` 必须等于子盘的 `uuidLinkage`
- 子盘的 `uuidParentModify` 非零时，候选文件的 `uuidModify` 也必须相等
- 子盘的 `uuidParentModify` 为零时，只按 `uuidCreate` 匹配

错误映射：

| 条件 | 返回 |
| --- | --- |
| `DIFF` 盘 `uuidLinkage` 为零 | `LAYOUT_ERROR` |
| 没有候选文件匹配 `uuidCreate`（父盘缺失） | `NOT_FOUND` |
| 有候选文件匹配 `uuidCreate`，但 `uuidModify` 都不匹配 | `LAYOUT_ERROR` |
| 匹配 `uuidCreate` 和 `uuidModify` 的候选文件多于一个 | `LAYOUT_ERROR` |
| 父盘链成环 | `LAYOUT_ERROR` |
| 父盘与子盘的 `disk_size`、`block_size` 或 `blocks_in_image` 不同 | `LAYOUT_ERROR` |
| 父盘自身布局错误 | 返回父盘打开时的错误（`LAYOUT_ERROR` 或 `UNSUPPORTED`） |

- 找到唯一父盘后递归解析父盘链，直到 `NORMAL` 或 `FIXED` 基础盘
- 多个子盘可以共用同一父盘
- 父盘与子盘在打开时必须位于同一目录；父盘扫描不进入子目录，也不修改候选文件
- 关闭子盘时释放整条父盘链
- 通过内部创建接口指定父盘路径时，创建过程会打开父盘校验容量、block size 和链，并把父盘挂到新建上下文，创建后可以直接读取父盘数据；只指定父盘 UUID 时，同目录存在匹配父盘就挂接，父盘不存在时创建仍成功，但读取未分配块返回 `NOT_FOUND`，之后重新打开也返回 `NOT_FOUND`

## 4. 创建默认值

通过公开插件入口创建 VDI 时，只传入新建逻辑盘容量，其余参数取默认值：

| 参数 | 默认值 |
| --- | --- |
| `image_type` | `NORMAL` |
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
- `blocks_allocated`：`NORMAL` 和 `DIFF` 初始为 `0`，`FIXED` 初始为 `blocks_in_image`
- `offset_bmap`：`72 + 400` 向上对齐到 `1 MiB`
- `offset_data`：`offset_bmap + block_map_bytes` 向上对齐到 `1 MiB`
- 初始宿主文件大小：`NORMAL` 和 `DIFF` 到 `offset_data`，`FIXED` 到数据区末尾

创建约束：

- 对不存在的目标，先校验容量、布局和父盘参数，再排他创建文件；校验失败不会留下空文件。`ALLOW_CREATE` 打开已有非空镜像时不需要创建容量。

- `disk_size` 必须非零并按 `512` 字节对齐
- `block_size` 是 `524288`（512 KiB）到 `8388608`（8 MiB）之间的 2 的幂（新建范围；打开已有镜像支持 128 KiB–128 MiB）
- `block_extra` 非零时是 `block_size` 以内的 2 的幂
- VDI 只暴露 512 字节逻辑扇区；公开 `open` 收到非 `0` 且非 `512` 的 `sector_size` 时返回 `UNSUPPORTED`，不创建或修改镜像文件

`FIXED` 盘、自定义 block size、`block_extra` 和 `DIFF` 盘通过插件内部 `vdi_file_options` 创建，不进入公开打开参数：

- `create_image_type`：`NORMAL`、`FIXED` 或 `DIFF`
- `create_block_size`、`create_block_extra`
- `create_parent_path`：从父盘路径取得容量、block size、`uuidCreate` 和 `uuidModify`；未指定容量或 block size 时沿用父盘值，指定值必须与父盘一致
- `create_parent_image_uuid`、`create_parent_modify_uuid`：没有父盘路径时直接写入 `uuidLinkage` 和 `uuidParentModify`，此时必须指定 `disk_size`
- 基础盘创建时传入父盘选项返回 `INVALID_ARGUMENT`；`DIFF` 盘创建时没有任何父盘信息返回 `INVALID_ARGUMENT`

公开插件 `open` 只创建 `NORMAL` 基础盘，不改变公开 `img_open_request` 结构。

## 5. Safe Repair

VDI 的打开期检查与修复走同一路径：`vdi_context_check_repair` 以 `apply` 区分只检查与执行修复，journal 恢复和未提交尾部恢复也只在可写 `SAFE_REPAIR` 打开时应用。普通打开（不带 `SAFE_REPAIR`，含可写和只读）只做检测，不写宿主文件；只读打开带 `SAFE_REPAIR` 时检测到可修复项返回 `UNSUPPORTED + REPAIRABLE`，同样不写盘。

### 5.1 检查项与可修复项

可安全修复项：

- `VDI_REPAIR_IMAGE_UUID_IF_ZERO`：`uuidCreate` 为零时生成新 UUID
- `VDI_REPAIR_MODIFY_UUID_IF_ZERO`：`uuidModify` 为零时生成新 UUID
- `VDI_REPAIR_CLEAR_BASE_LINKAGE`：基础盘 `uuidLinkage` 或 `uuidParentModify` 非零时清零；`DIFF` 盘保留父盘 UUID，不清除父子关系
- `VDI_REPAIR_FIXED_BLOCK_MAP`：固定盘块表非恒等映射重写为恒等块表

修复约定：

- 先完成全部检查，再统一应用修复，修复后重建分配状态、写回头部并 `flush`
- 不带 `SAFE_REPAIR` 时检查不修改内存中的头字段，也不写文件
- 无法安全推断时直接拒绝，不猜修

已知不进入公开修复路径的检查项：

`blocks_allocated` 与实际块表不一致时，非固定盘在 `load_block_map -> rebuild_allocation_state` 阶段失败，固定盘在头部校验阶段失败；公开打开统一返回 `LAYOUT_ERROR + UNREPAIRABLE`，即使带 `SAFE_REPAIR` 也不写文件。

以下高风险坏图直接拒绝，归 `LAYOUT_ERROR + UNREPAIRABLE`：

- 块表项越界
- 多个逻辑块指向同一物理块
- 宿主文件被截断，已分配块区域缺失
- `offset_bmap`、`offset_data`、`blocks_in_image` 等布局字段不自洽

### 5.2 公开打开状态矩阵

| 打开条件与镜像情况 | 返回与状态 | 写入与句柄 |
| --- | --- | --- |
| 干净镜像，打开或创建成功（含带 `SAFE_REPAIR`、`READ_ONLY` 的合法 flags） | `OK + CLEAN` | 返回有效 `img_instance`；只读打开拒绝写、`fill_range`，`resize` 管理回调返回 `UNSUPPORTED` |
| 存在可修复元数据或可恢复 journal / 未提交尾部，不带 `SAFE_REPAIR` | `LAYOUT_ERROR + REPAIRABLE` | 不写盘，不返回有效 `img_instance` |
| 存在可修复项，可写且带 `SAFE_REPAIR` | `OK + CLEAN` | 完成修复/恢复并 `flush`，返回有效 `img_instance` |
| 存在可修复项，`READ_ONLY \| SAFE_REPAIR` | `UNSUPPORTED + REPAIRABLE` | 不写盘 |
| 不可修复或不合法镜像，含带 `SAFE_REPAIR` | `LAYOUT_ERROR + UNREPAIRABLE` | 不写盘 |
| `UNDO` 或未知镜像类型、非 512 扇区等不支持项 | `UNSUPPORTED + UNKNOWN` | 不写盘 |
| 文件不存在、I/O 或参数错误 | 既有错误状态 + `UNKNOWN` | 按对应错误处理 |
| `MUST_CREATE \| SAFE_REPAIR`（含目标已存在或不存在） | `UNSUPPORTED + UNKNOWN` | 不创建、不修改文件；由公共 `validate_open_flags` 统一检查 |

`DIFF` 盘的 journal 恢复先于父链解析执行；若恢复完成后父链解析失败，已恢复的子盘会保留恢复结果并返回对应错误，父盘文件不被修改。`vdi_context_check_repair` 的安全修复项在父链解析之后执行，父链解析失败时不进入修复写回。

修复项与打开结果的对应行为：

| 项目 | 不带 `SAFE_REPAIR` 的可写或只读打开 | 可写 `SAFE_REPAIR` 打开 |
| --- | --- | --- |
| `image uuid == 0` | `LAYOUT_ERROR + REPAIRABLE`，文件不变 | 补新 image uuid，`OK + CLEAN` |
| `modify uuid == 0` | `LAYOUT_ERROR + REPAIRABLE`，文件不变 | 补新 modify uuid，`OK + CLEAN` |
| 基础盘 `linkage/parent modify uuid` 非零 | `LAYOUT_ERROR + REPAIRABLE`，文件不变 | 清空基础盘 linkage，`OK + CLEAN` |
| 差分盘 `linkage/parent modify uuid` 非零 | 保持父盘关系，正常打开 | 保持父盘关系，不执行清除 |
| fixed 盘块表非恒等映射 | `LAYOUT_ERROR + REPAIRABLE`，文件不变 | 重写为恒等块表，`OK + CLEAN` |
| 可恢复 journal / 未提交尾部 | `LAYOUT_ERROR + REPAIRABLE`，文件不变 | 完成恢复或截断尾部，`OK + CLEAN` |
| `READ_ONLY \| SAFE_REPAIR` 遇到上述可修复项 | `UNSUPPORTED + REPAIRABLE`，文件不变 | — |

## 6. 逻辑容量调整

`img_instance_resize` 修改 `header.disk_size` 并同步更新头信息、块表、已分配计数和宿主文件：

- `NORMAL` 盘扩容：增加 `FREE` 逻辑块，新增区间读零，不立即分配物理块
- `NORMAL` 盘缩容：丢弃尾部逻辑块，释放对应物理块；保留块如果指向新块数范围外的物理块，会先复制到空闲物理块再提交新块表；`ZERO` 项保持 `ZERO`；宿主文件截断到新的数据区末尾
- `FIXED` 盘扩容：扩展宿主文件并清零新增物理块，块表和已分配计数同步扩展
- `FIXED` 盘缩容：截断宿主文件，块表和已分配计数同步收缩
- `DIFF` 盘：目标容量等于当前容量时返回 `OK`；任何容量变化返回 `UNSUPPORTED`，因为父盘只读且父子盘容量必须相同
- 目标容量必须非零并按 `512` 字节对齐
- 目标容量计算出的 `offset_bmap` 或 `offset_data` 与当前布局不同时返回 `UNSUPPORTED`，不移动数据区
- 约束检查失败时返回错误，逻辑容量和已有数据保持不变

## 7. Discard 和 Compact

`discard` 和 `compact` 支持 `NORMAL` 和 `DIFF` 盘，`FIXED` 盘返回 `UNSUPPORTED`。

- 整块 discard：已分配块释放物理块并把块表项设为 `ZERO`；`DIFF` 盘的 `FREE` 块也设为 `ZERO`，丢弃后不回退父盘
- 部分 discard：已分配块在事务提交阶段把对应区间清零；`DIFF` 盘的 `FREE` 块先按写时复制复制父盘块并清零该区间，再把结果写入块表；基础盘的 `FREE`/`ZERO` 块部分丢弃不分配物理块
- `NORMAL` 盘 compact：全零的已分配块转 `ZERO`，随后打包已分配物理块并截断宿主文件
- `DIFF` 盘 compact：全零的已分配块转 `ZERO`；与父盘对应逻辑块内容相同的已分配块转 `FREE`；其余已分配块保留；随后打包已分配物理块并截断宿主文件
- 父盘文件在子盘的 discard 和 compact 过程中只读，字节不变化
- 块表、`blocks_allocated`、宿主文件大小和父盘关系在事务提交后保持一致

## 8. Journal 恢复

`NORMAL` 和 `DIFF` 盘的 `discard` 和 `compact` 使用追加在宿主文件末尾的 journal。`FIXED` 盘不携带 journal。`journal/` 目录中，`layout.c` 计算布局，`record.c` 处理记录和标记，`transaction.c` 写入事务，`recovery.c` 判断是否重放并完成恢复。

打开已有盘时先校验头部并走 journal 检查/恢复路径：

- 不带 `SAFE_REPAIR` 时只检测 journal 状态：有效 journal、需前滚/回滚的事务、半写 marker、未提交尾部扩展和 legacy 事务尾部都返回 `LAYOUT_ERROR + REPAIRABLE`，不重放、不截断、不写文件，也不返回有效 `img_instance`
- `READ_ONLY | SAFE_REPAIR` 检测到可恢复项返回 `UNSUPPORTED + REPAIRABLE`，不写文件
- 可写 `SAFE_REPAIR` 才执行前滚/回滚或尾部截断，清除 journal 后重新载入头部与块表，再解析父盘链，返回 `OK + CLEAN`
- 无法确认的 journal（例如 CRC 损坏、块表重复、非整块跨度尾部、`data_end` 处存在 journal 头或损坏 marker）返回 `LAYOUT_ERROR + UNREPAIRABLE`，即使带 `SAFE_REPAIR` 也不修改宿主文件

无未提交 journal 时，若宿主文件在块表描述的 `data_end` 之后带有完整物理块跨度（`block_size + block_extra`）的非零尾部，且 `data_end` 处不以 journal 头 magic 开头，视为追加分配后未持久化块表即异常退出的未提交分配尾部；只有可写 `SAFE_REPAIR` 打开才截断回 `data_end`（与全零尾部同样回滚），普通打开只上报 `REPAIRABLE`。

cleared-trailer 残留尾部沿用既有行为：start marker 有效且 trailer magic 为 cleared 时视为事务提交已完成、仅最终截断中断，打开不触发截断，也不上报为可修复；其余布局、块表或父链检查照常进行。

测试覆盖：

- 打开结果矩阵：干净镜像创建/普通/只读/只读或可写 `SAFE_REPAIR` 返回 `CLEAN`；只读 `SAFE_REPAIR` 仍拒绝写；`MUST_CREATE | SAFE_REPAIR` 返回 `UNSUPPORTED + UNKNOWN` 且不创建文件；缺失文件返回 `NOT_FOUND + UNKNOWN`
- 元数据修复状态：UUID 清零与固定盘块表交换在普通打开返回 `LAYOUT_ERROR + REPAIRABLE` 且文件不变；`READ_ONLY | SAFE_REPAIR` 返回 `UNSUPPORTED + REPAIRABLE` 且文件不变；可写 `SAFE_REPAIR` 返回 `OK + CLEAN` 并写回；重复块表项、越界项、宿主截断和布局字段不自洽返回 `LAYOUT_ERROR + UNREPAIRABLE`，带 `SAFE_REPAIR` 也不写文件
- 未提交全零尾部扩展在不带 `SAFE_REPAIR` 时上报 `REPAIRABLE` 且不截断，只读 `SAFE_REPAIR` 上报 `REPAIRABLE` 且不截断，可写 `SAFE_REPAIR` 截回块表末尾
- 未提交非零整物理块跨度尾部在不带 `SAFE_REPAIR` 时上报 `REPAIRABLE` 且不变，可写 `SAFE_REPAIR` 截回块表末尾
- 非整块跨度的未对齐尾部在带或不带 `SAFE_REPAIR` 时都返回 `LAYOUT_ERROR + UNREPAIRABLE`，拒绝打开且文件大小不变
- 校验通过的 journal 在不带 `SAFE_REPAIR` 时上报 `REPAIRABLE` 且不重放，只读 `SAFE_REPAIR` 返回 `REPAIRABLE` 且不变，可写 `SAFE_REPAIR` 前滚并清除尾部
- start marker / apply marker 半写：普通打开上报 `REPAIRABLE` 且不变，可写 `SAFE_REPAIR` 回滚；首字节半写同样按可修复处理
- journal CRC 损坏、非前缀垃圾 marker 在带或不带 `SAFE_REPAIR` 时都返回 `LAYOUT_ERROR + UNREPAIRABLE`，拒绝打开且不截断文件
- 块表重复项在带或不带 `SAFE_REPAIR` 时都返回 `LAYOUT_ERROR + UNREPAIRABLE`，拒绝打开且不截断文件
- `DIFF` 盘 journal 普通打开上报 `REPAIRABLE` 且文件不变，可写 `SAFE_REPAIR` 前滚后保留 `ZERO`/`FREE` 块表项、分配计数和父盘 UUID

## 9. 验证

构建、测试和 VDI 样本验证记录见 [VDI 验证记录](../../validation/vdi-verification.md)。
