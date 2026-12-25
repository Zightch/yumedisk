# imgfmt Resource Checker Draft

> 状态：已作废（2026-12-25）。原 `imgfmt` 子项目、资源树和 `img_res_checker` 模型
> 不再沿用；本文只保留原文用于追溯，当前执行依据见
> [`docs/tmp/todo-mkfs-img-plugin.md`](../../todo-mkfs-img-plugin.md) 和
> [归档说明](./README.md)。

## 1. 目标要求

`imgfmt` 需要从当前单 `img_io` 直开模型，收敛到“资源树 + 资源检查器 + 最终 file 对象”的统一打开模型。

本轮目标要求如下：

- `imgfmt` 保持纯计算层定位。
- `imgfmt` 不处理任何文件路径，不扫描目录，不尝试寻找父盘文件。
- `imgfmt` 不直接创建宿主文件 I/O 对象，只消费上层已经准备好的 `img_io`。
- `imgfmt` 右侧资源模型采用“节点内多 item，节点间单父链”的树结构。
- `imgfmt` 把“资源补全 / 资源校验 / 安全修复”与“最终 `img_file` 运行时”拆层。
- `imgfmt` 在发现资源不足时，只向上层抛出“需要什么资源”的请求；由上层自行解析路径、打开文件、构造 `img_io`、更新资源树，再通知检查器继续推进。
- 长期该模型必须同时适用于：
  - 单文件 raw
  - 单文件 VDI
  - VDI 差分子盘 + 只读父盘
  - 后续 VMDK 多 extent
  - 后续 QCOW2 / VHD / VHDX backing chain
- 当前 `VMDK` 第一阶段范围先只处理：
  - `Workstation / Fusion`
  - hosted 日常单机 VM
  - `monolithicSparse`
  - `img_file` 构造后资源冻结

## 2. 当前现状

当前公开打开接口仍是单 `img_io` 直开：

- `img_io`
  - 单个宿主 I/O 对象
  - 暴露 `read_at / write_at / fill_range / resize / flush / close`
- `img_file`
  - 单个统一文件级对象
  - 向左提供盘语义
- `img_file_open(img_io* host_io, ...)`
  - 只接受一个 `img_io`
  - 由 `format` 决定走 raw 或 VDI

当前结构存在的问题：

- 无法表达“一个镜像节点内部有多份底层 I/O 文件”。
- 无法表达“一个镜像节点依赖父盘节点”。
- 无法表达“当前资源不足，需要上层补齐父盘或 extent”。
- 无法把“检查阶段的资源状态机”和“已可读写的最终 file 对象”拆开。
- 当前 `VDI` 修复逻辑把 `link_uuid / parent_uuid` 非零默认视为 base 异常，这只适用于 base 盘，不适用于差分盘。

当前 `VDI` 侧已有可复用内容：

- 已有 `image_uuid / modify_uuid / link_uuid / parent_uuid` 读写接口。
- 已有 dynamic / fixed 盘读取与写入路径。
- 已有 block map / 分配态重建逻辑。

当前缺失内容：

- `VDI DIFF` 类型及父盘回退读语义。
- `img_res / img_node / img_item` 资源树模型。
- `img_res_checker` 资源检查器状态机。
- 向上层抛资源请求并等待回填的接口。

## 3. 设计约定

### 3.1 `img_io`

`img_io` 保持现有纯 I/O 契约，不混入格式层和资源层职责。

固定能力保持为：

- 任意偏移读
- 任意偏移写
- 任意范围填充
- `resize`
- `flush`
- `close`

固定约束保持为：

- 合法访问区间始终是 `[0, size_bytes)`
- 越界读写直接失败
- 不允许在 `write_at` 越界时偷偷扩容
- `resize` 只负责尾部扩容 / 尾部裁剪

### 3.2 `img_item`

`img_item` 表示某个 `img_node` 内的一个底层元素。

它直接持有一个 `img_io*`，并携带这个元素的角色和逻辑覆盖范围。

建议草案结构：

```c
typedef struct img_item {
    img_io* io;
    uint32_t role;
    uint32_t flags;
    uint64_t logical_offset_bytes;
    uint64_t logical_size_bytes;
} img_item;
```

语义固定为：

- `item`
  - 只描述当前节点内部消耗的一个底层 I/O 元素
  - 例如主数据文件、descriptor、extent、元数据 sidecar
- 不允许把父盘节点直接摊平成同一节点里的 `item`

### 3.3 `img_node`

`img_node` 表示资源树中的一个镜像节点。

建议草案结构：

```c
typedef struct img_node {
    uint32_t node_id;
    img_format_kind format;
    img_item* items;
    size_t item_count;
    struct img_node* parent;
    const void* format_options;
    size_t format_options_size;
} img_node;
```

语义固定为：

- 一个节点内部可以有多个 `item`
- 一个节点最多只有一个父节点
- `items[]` 只描述本节点内部的多文件 / 多 extent / 元数据文件
- `parent` 只描述 backing / diff / snapshot 父链

### 3.4 `img_res`

`img_res` 表示某个镜像最终依赖的资源树。

上层先构造最小初始资源，再随着检查器请求逐步补齐，直到 `img_res` 齐备。

建议草案结构：

```c
typedef struct img_res {
    img_node* root;
    size_t node_count;
    uint32_t flags;
} img_res;
```

语义固定为：

- `img_res` 是资源树本体，不是状态机
- 上层负责创建、更新、销毁 `img_res`
- `img_file` 最终持有已经拼齐并冻结的 `img_res`
- 当前阶段一旦 `img_file` 构造完成，`img_res` 立即冻结
- 当前阶段不允许 `img_file` 运行期继续请求新增 `item` 或新增 `parent`

### 3.5 `img_res_checker`

`img_res_checker` 是专门负责检查、补全、修复资源树的状态机对象。

它的职责固定为：

- 检查当前 `img_res` 的资源是否齐全
- 检查当前 `img_res` 是否通过校验
- 对允许范围内的问题执行安全修复
- 在资源不足时向上层抛出 request
- 在资源齐全且通过校验后进入 `READY`

建议草案结构：

```c
typedef struct img_res_checker {
    img_format_kind format;
    img_res* res;
    uint32_t open_flags;
    uint32_t state;
    uint32_t checker_flags;
    void* user_data;
} img_res_checker;
```

建议状态至少包括：

- `INIT`
- `CHECKING`
- `NEEDS_RESOURCE`
- `READY`
- `ERROR`

当前约定是：

- 原先草案里的 `open session`，现在统一改名理解为 `img_res_checker`
- 它不是最终 file 对象
- 它只负责把资源树推进到“可安全创建 file”的状态

### 3.6 `img_file`

`img_file` 只在资源树已经拼齐、通过校验并完成必要安全修复后才允许创建。

固定语义为：

- `img_file` 是最终运行时对象
- 它消费的是已经拼齐并冻结的 `img_res`
- `img_file` close 只释放 `imgfmt` 自己的 runtime context
- `img_io` 生命周期默认仍由上层管理，除非后续单独引入拥有权策略

当前阶段再补一条硬约束：

- `img_res_checker` 只存在于打开阶段
- 一旦 `img_file` 构造完成，检查器职责结束
- 当前阶段不为 `img_file` 设计运行期 request 接口
- 如果后续接入 `twoGbMaxExtentSparse` 这类运行期可能新增本地 extent 的格式，再单独放开“节点内 local item 扩展请求”

## 4. 检查器流程

### 4.1 初始化

上层先构造某个镜像的初始 `img_res`，最小形态通常是：

```text
img_res
  -> root img_node
  -> root.items[0]
  -> root.items[0].io = 上层已经打开好的 img_io
```

然后初始化检查器：

- `img_res_checker_init(...)`
- 指定目标格式
- 指定 `open_flags`
- 可选携带 request / ready 回调和用户上下文

这里要说明：

- 回调只是一层外部包装
- 检查器内部仍是显式状态机对象
- 上层必须能在收到 request 后自己修改原始 `img_res`

### 4.2 推进与判定

检查器推进时，需要按下面的固定约定判定：

- 资源齐全且校验通过
  - 进入 `READY`
- 资源齐全但存在可安全修复问题
  - 先修复
  - 修复成功后进入 `READY`
- 资源齐全但存在不可安全修复问题
  - 进入 `ERROR`
- 资源不齐，但当前局部信息可信，足以安全推导缺失资源
  - 产出 request
  - 进入 `NEEDS_RESOURCE`
- 资源不齐，但当前局部信息可先安全修复后再可信
  - 先修复
  - 再产出 request
- 资源不齐，且当前局部信息不可信，无法安全推导缺失资源
  - 进入 `ERROR`

因此，“校验不通过且资源不齐”不是单独一种统一结论，而是要继续分流：

- 能先安全修再继续请求，就允许推进
- 不能安全修且无法安全推导请求，就直接报错

### 4.3 Request 模型

当 `imgfmt` 发现资源不足时，不自己继续做文件层动作，而是向上层抛一个 request。

建议 request 类型：

```c
#define IMG_RES_REQUEST_NONE 0U
#define IMG_RES_REQUEST_PARENT_NODE 1U
#define IMG_RES_REQUEST_LOCAL_ITEM 2U
```

含义：

- `PARENT_NODE`
  - 当前节点需要一个父节点
  - 常用于 VDI diff / QCOW2 backing / VHD differencing
- `LOCAL_ITEM`
  - 当前节点还缺少本地 extent / metadata / sidecar
  - 常用于多文件 VMDK

公共请求头采用“通用信封头 + 变长 payload”的结构。

建议 request 结构：

```c
typedef struct img_res_request {
    uint64_t total_size;
    uint32_t type;
    uint32_t request_id;
    uint32_t node_id;
    uint32_t flags;
    uint8_t payload[1];
} img_res_request;
```

字段语义：

- `total_size`
  - 整个请求对象总长度，包含头和 payload
- `type`
  - 请求类型
  - 使用固定宽度整数，不在公共 ABI 中直接暴露 `enum`
- `request_id`
  - 当前检查器内部的请求编号
  - 上层补资源时可按该编号精确回填
- `node_id`
  - 当前请求所属的资源树节点编号
- `flags`
  - 跨格式的通用约束位
  - 例如父盘必须只读、必须同格式、是否允许空 payload
- `payload`
  - 变长请求体
  - 具体布局由 `type` 决定

设计约束：

- 公共头只保留跨格式通用字段
- VDI / VMDK / QCOW2 等格式专有需求一律进入 `payload`
- `imgfmt` 只负责产生请求和校验回填资源，不负责解释任何路径
- 不在公共 ABI 中直接暴露 `enum`，避免不同编译器对枚举宽度处理不一致

例如：

- `IMG_RES_REQUEST_PARENT_NODE`
  - `payload` 可为 `vdi parent request payload`
  - 内部携带：
    - 期望父盘格式
    - 期望父盘 `image_uuid`
    - 期望父盘 `modify_uuid`
    - 期望 `disk_size / block_size / block_extra`
- `IMG_RES_REQUEST_LOCAL_ITEM`
  - `payload` 可为 `vmdk extent request payload`
  - 内部携带：
    - 缺失 item 的 role
    - 逻辑偏移
    - 逻辑大小

### 4.4 上层回填

上层收到 request 后，负责：

- 路径解析
- 父盘定位
- 打开宿主文件
- 构造 `img_io`
- 更新原来的 `img_res`
- 通知检查器资源已更新

建议主流程接口逐步转向：

- `img_res_checker_init(...)`
- `img_res_checker_step(...)`
- `img_res_checker_get_request(...)`
- `img_res_checker_notify_res_updated(...)`
- `img_file_build_from_res(...)`

检查器可以额外提供：

- request 回调
- `READY` 回调

但这些都只是包装层，核心结构仍是“显式检查器 + 显式资源树更新”。

当前阶段这里再固定一条：

- request 只存在于 `img_res_checker` 打开阶段
- 当前阶段不存在 `img_file` 运行期继续向上层要资源的公开接口

## 5. 单文件快捷入口

现有：

```c
img_status img_file_open(
    img_io* host_io,
    const img_file_open_options* options,
    img_file* out_file,
    img_file_open_result* out_result);
```

不删除，但应转为兼容快捷包装层：

- 自动构造一个只有一个 root node、一个 primary item 的最小 `img_res`
- 自动创建一个最小 `img_res_checker`
- 自动推进到 `READY`
- 最后再创建 `img_file`

它后续的定位固定为：

- 继续服务单文件简单格式
- 继续服务历史调用方
- 不再作为多文件 / 父子盘能力的唯一结构继续扩展

如果当前打开目标属于第一阶段 `VMDK` 范围，则该快捷入口的冻结语义同样成立：

- 打开完成后资源冻结
- 不支持运行期新增 extent
- 不支持运行期新增父盘链

## 6. VDI 快照链的最小约定

`VDI` 快照主路径约定为：

- 父盘只读
- 子盘差分
- 读时优先子盘，未分配则回退父盘
- 写时只写子盘

差分盘基本要求：

- 子盘 `image_type == DIFF`
- 必须提供父节点
- `child.link_uuid == parent.image_uuid`
- `child.parent_uuid == parent.modify_uuid`
- `disk_size / block_size / block_extra` 必须一致

base 盘要求：

- `link_uuid == 0`
- `parent_uuid == 0`

当前修复逻辑必须同步分流：

- base 盘可以清 `link_uuid / parent_uuid`
- diff 盘不允许被按 base 规则清链

## 7. 工作内容

建议按以下顺序推进：

1. 新增文档，定义 `img_res / img_node / img_item / img_res_checker` 模型。
2. 在 `include/img/` 中新增资源树、检查器、request 公共接口草案。
3. 保留旧 `img_file_open(img_io*, ...)`，将其收成快捷包装。
4. 让 `img_open` 内部先能吃 `img_res`。
5. 为 `VDI` 新增 `DIFF` 类型与元数据校验逻辑。
6. 实现 `VDI` 子盘未分配块回退父盘读路径。
7. 调整 `VDI` repair 规则，按 base / diff 分流。
8. 为后续 `VMDK` 文档补清“当前只收 `Workstation / Fusion + monolithicSparse + 资源冻结`”。
9. 再考虑单独的 `imgsnap` 或其他上层快照工具。

## 8. 开发原则约束

- 遵循单一来源原则：
  - 父盘路径和文件发现逻辑只属于上层，不属于 `imgfmt`
  - `imgfmt` 只消费上层交付的 `img_res`
- 遵循边界检查原则：
  - 父子链合法性、extent 齐全、格式匹配由 `imgfmt` 在检查器入口统一校验
- 遵循结构重构与层次依赖原则：
  - 先把资源树、检查器、request、最终 file 拆开，再接具体格式实现
  - 不接受继续把“找父盘”或“找 extent”的逻辑临时塞进单个格式实现
- 遵循删除优先原则：
  - 旧的单 `img_io` 假设只保留为兼容快捷入口，不再作为唯一结构扩展
- 遵循文档跟随实现原则：
  - 实现后，`tmp` 草案要及时删除并把内容并入正式 `imgfmt` 文档，不保留长期的两套说明
