# imgfmt Open Session Draft

## 1. 目标要求

`imgfmt` 需要从当前单 `img_io` 直开模型，收敛到适用于多文件格式、父子差分链和后续快照能力的统一打开模型。

本轮目标要求如下：

- `imgfmt` 保持纯计算层定位。
- `imgfmt` 不处理任何文件路径，不扫描目录，不尝试寻找父盘文件。
- `imgfmt` 不直接创建宿主文件 I/O 对象，只消费上层已经准备好的 `img_io`。
- `imgfmt` 右侧资源模型采用“节点内多 slot，节点间单父链”的树结构。
- `imgfmt` 打开流程采用显式 session 状态机，而不是隐式回调式文件发现。
- `imgfmt` 在发现资源不足时，只向上层抛出“需要什么资源”的请求，由上层自行解析路径、打开文件、构造 `img_io`，再补回 session。
- 该模型必须同时适用于：
  - 单文件 raw
  - 单文件 VDI
  - VDI 差分子盘 + 只读父盘
  - 后续 VMDK 多 extent
  - 后续 QCOW2 / VHD / VHDX backing chain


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
- `imgfmt` 当前还没有面向快照链的正式打开模型。
- 当前 `VDI` 修复逻辑把 `link_uuid / parent_uuid` 非零默认视为 base 异常，这只适用于 base 盘，不适用于差分盘。

当前 `VDI` 侧已有可复用内容：

- 已有 `image_uuid / modify_uuid / link_uuid / parent_uuid` 读写接口。
- 已有动态 / 固定盘读取与写入路径。
- 已有 block map / 分配态重建逻辑。

当前缺失内容：

- `VDI DIFF` 类型及父盘回退读语义。
- 资源树模型。
- session 状态机。
- 向上层抛资源请求的接口。


## 3. 设计收口

### 3.1 右侧资源树

`imgfmt` 右侧资源模型统一采用树结构：

- 一个 `img_source_node` 表示一个镜像节点。
- 一个节点内部有多个并列 `img_io_slot`。
- 一个节点最多只有一个父节点。
- 整体结构是“节点内多 slot，节点间单父链”的树。

语义如下：

- `slot`
  - 只描述本节点内部消耗的底层 I/O 元素。
  - 例如主数据文件、extent 文件、元数据文件。
- `parent`
  - 只描述 backing / diff / snapshot 父链关系。
  - 不允许把父盘资源直接摊平混入本节点 slot 数组。

建议草案结构：

```c
typedef struct img_io_slot {
    img_io* io;
    uint32_t role;
    uint32_t flags;
    uint64_t logical_offset_bytes;
    uint64_t logical_size_bytes;
} img_io_slot;

typedef struct img_source_node {
    img_format_kind format;
    const img_io_slot* slots;
    size_t slot_count;
    const struct img_source_node* parent;
    const void* format_options;
    size_t format_options_size;
} img_source_node;
```

推荐固定约束：

- 每个节点只允许一个父节点。
- 每个节点至少有零个或多个 slot。
- `imgfmt` 不拥有 `img_io` 生命周期，`img_io` 仍由上层创建和销毁。
- `imgfmt` 只在 `img_file` close 时释放自己内部 runtime context，不负责关闭上层交付的 `img_io`，除非后续明确单独引入拥有权策略。


### 3.2 Open Session

打开流程不再只是一跳 `img_file_open(...)`，而是新增显式 session：

- `img_open_session`
  - 维护当前构建中的资源树和打开状态。
- `img_open_request`
  - 由 `imgfmt` 抛给上层的资源需求描述。
- 上层负责消费 request，并补资源回来。

建议状态机：

- `INIT`
- `PARSE_NODE`
- `NEEDS_RESOURCE`
- `VALIDATE_RESOURCE`
- `BUILD_RUNTIME`
- `READY`
- `ERROR`

行为约束：

- `imgfmt` 只负责：
  - 解析当前节点头部/元数据
  - 判断是否还缺父节点或本地 slot
  - 校验补回资源是否合法
  - 资源完整后构造最终 `img_file`
- 上层负责：
  - 路径解析
  - 父盘定位
  - 打开宿主文件
  - 构造 `img_io`
  - 组织 `slot`
  - 将资源补回 session


### 3.3 Request 模型

当 `imgfmt` 发现资源不足时，不自己继续做文件层动作，而是向上层抛一个 request。

建议 request 类型：

```c
#define IMG_OPEN_REQUEST_NONE 0U
#define IMG_OPEN_REQUEST_PARENT_NODE 1U
#define IMG_OPEN_REQUEST_LOCAL_SLOT 2U
```

含义：

- `PARENT_NODE`
  - 当前节点需要一个父节点。
  - 常用于 VDI diff / QCOW2 backing / VHD differencing。
- `LOCAL_SLOT`
  - 当前节点还缺少本地 extent / metadata / sidecar。
  - 常用于多文件 VMDK 等格式。

公共请求头不再把 VDI 等格式专有字段直接摊平，而是采用“通用信封头 + 变长 payload”的结构。

建议 request 结构：

```c
typedef struct img_open_request {
    uint64_t total_size;
    uint32_t type;
    uint32_t request_id;
    uint32_t node_id;
    uint32_t flags;
    uint8_t payload[1];
} img_open_request;
```

字段语义：

- `total_size`
  - 整个请求对象总长度，包含头和 payload。
- `type`
  - 请求类型。
  - 使用固定宽度整数，不在公共 ABI 中直接暴露 `enum`。
- `request_id`
  - 当前 session 内部的请求编号。
  - 上层补资源时可按该编号精确回填。
- `node_id`
  - 当前请求所属的资源树节点编号。
- `flags`
  - 跨格式的通用约束位。
  - 例如父盘必须只读、必须同格式、是否允许空 payload。
- `payload`
  - 变长请求体。
  - 具体布局由 `type` 决定。

设计约束：

- 公共头只保留跨格式稳定字段。
- VDI / VMDK / QCOW2 等格式专有需求一律进入 `payload`。
- `imgfmt` 只负责产生请求和校验回填资源，不负责解释任何路径。
- 不在公共 ABI 中直接暴露 `enum`，避免不同编译器对枚举宽度处理不一致。

例如：

- `IMG_OPEN_REQUEST_PARENT_NODE`
  - `payload` 可为 `vdi parent request payload`
  - 内部携带：
    - 期望父盘格式
    - 期望父盘 `image_uuid`
    - 期望父盘 `modify_uuid`
    - 期望 `disk_size / block_size / block_extra`
- `IMG_OPEN_REQUEST_LOCAL_SLOT`
  - `payload` 可为 `vmdk extent request payload`
  - 内部携带：
    - 缺失 slot 的 role
    - 逻辑偏移
    - 逻辑大小

这些信息是否存在、如何布局，由各请求类型自己的 payload 结构决定，而不是再回到公共头里追加格式字段。


### 3.4 单文件快捷入口

现有：

```c
img_status img_file_open(
    img_io* host_io,
    const img_file_open_options* options,
    img_file* out_file,
    img_file_open_result* out_result);
```

不删除，但应转为快捷包装层：

- 自动构造一个只有一个 `PRIMARY` slot 的 `img_source_node`
- 自动创建一个最小 session
- 对不需要补资源的简单格式继续保持一跳打开体验

新主接口应逐步转向：

- `img_open_session_init(...)`
- `img_open_session_step(...)`
- `img_open_session_get_request(...)`
- `img_open_session_supply_parent(...)`
- `img_open_session_supply_slot(...)`
- `img_open_session_build_file(...)`


## 4. VDI 快照链的最小收口

`VDI` 快照主路径收为：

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


## 5. 工作内容

建议按以下顺序推进：

1. 新增正式文档，明确资源树与 session 模型。
2. 在 `include/img/` 中新增 `img_source_node` / `img_open_session` / `img_open_request` 公共接口草案。
3. 保留旧 `img_file_open(img_io*, ...)`，将其收成快捷包装。
4. 让 `img_open` 内部先能吃 `img_source_node`。
5. 为 `VDI` 新增 `DIFF` 类型与元数据校验逻辑。
6. 实现 `VDI` 子盘未分配块回退父盘读路径。
7. 调整 `VDI` repair 规则，按 base / diff 分流。
8. 再考虑单独的 `imgsnap` 或其他上层快照工具。


## 6. 开发原则约束

- 遵循单一真实来源原则：
  - 父盘路径和文件发现逻辑只属于上层，不属于 `imgfmt`。
  - `imgfmt` 只消费上层交付的资源树。
- 遵循边界闸口原则：
  - 父子链合法性、extent 完整性、格式匹配由 `imgfmt` 在打开边界统一校验。
- 遵循结构重构与层次依赖原则：
  - 先把资源树、session、请求接口拆开，再接具体格式实现。
  - 不接受继续把“找父盘”或“找 extent”的逻辑临时塞进单个格式实现。
- 遵循删除优先原则：
  - 旧的单 `img_io` 假设只保留为兼容快捷入口，不再作为唯一真实结构扩展。
- 遵循文档跟随实现原则：
  - 正式落地后，`tmp` 草案要及时收束到正式 `imgfmt` 文档，不保留长期双口径。
