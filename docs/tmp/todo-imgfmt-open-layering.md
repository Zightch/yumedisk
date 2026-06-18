# imgfmt 统一打开入口与接口分层 Todo

## 1. 目标要求

把 `imgfmt` 从“按格式分别公开 `raw/vdi` 打开函数、上层自己分发”的过渡态，收敛为“统一 `file` 打开入口 + 清晰的公开头文件分层”。

最终目标固定为：

- `mkfs`、`rust-cli`、`tauri-client`、`storer` 等上层程序只面对统一 `img_file`
- 具体镜像格式由 `imgfmt` 自己决定如何加载、校验、修复和暴露盘语义
- 通用公开接口面下沉到 `include/img`
- 格式专项公开接口面收敛到 `include/imgfmt`
- `imgfmt` 内部实现改成明确的组件目录和内部头布局，不再把内部实现细节和对公接口混在一起

这一轮目标要求固定为：

- `imgfmt` 提供统一 `file` 打开入口，支持至少 `RAW` 和 `VDI`
- 上层在打开时只表达“我要打开什么格式”或“是否自动识别”，不再自己分发到 `raw/vdi/xx` 薄层
- `imgfmt` 在打开阶段负责格式校验、元数据加载、必要的安全修复判断
- 安全修复语义固定为：
  - 先在内存中完成校验、修复计划和修复后自检
  - 只有确认修复结果成立后，才允许真正写回元数据
  - 如果在进入写回前失败，则原文件内容不改动
  - 如果修复不成立，则直接向上层返回错误
- 上层正常业务默认只使用统一 `img_file` 语义：
  - `read_at`
  - `write_at`
  - `fill_range`
  - `flush`
  - `close`
  - `size_bytes`
- `UUID`、`block map`、`header`、`repair`、`discard`、`compact` 这类格式细节不再下沉给 `mkfs/partition/fs`
- `testcmd` 继续保留格式专项调试入口，但这些入口归类为格式专项工具接口，不是上层业务主接口
- 对公头固定分两层：
  - `include/img`：稳定、通用、格式无关的公开 SDK
  - `include/imgfmt`：格式专项或格式管理专项的公开扩展接口

## 2. 当前现状

当前 `imgfmt` 处于“主能力已开始形成，但对公结构还没收干净”的阶段。

当前已成立的事实：

- `imgfmt` 已有通用对象：
  - `img_status`
  - `img_io`
  - `img_file`
- `imgfmt` 已有格式能力：
  - `raw`
  - `vdi`
- `vdi` 已支持：
  - 单文件
  - base disk
  - dynamic
  - fixed
  - `block_extra == 0` / `block_extra != 0`
  - 新建
  - UUID 读取 / 设置 / 重生
  - safe repair
  - discard
  - compact
- `mkfs` 当前已经能通过 `.vdi` 后缀接入 `imgfmt vdi`
- `VirtualBox` 联调闭环已经证明：
  - `mkfs` 可创建并格式化 `VDI`
  - `VirtualBox` 可挂载并写入文件
  - `imgfmt-testcmd` 可重新打开并读出 `GPT/FAT16/目录项/文件内容`

当前仍不干净的点：

- `imgfmt/include` 只有一层 `include/imgfmt`
- 通用对公头和格式专项头混在同一目录
- `img_io.h` 当前还夹带了偏宿主程序侧的 `img_io_options`
- `mkfs` 仍然自己按后缀分发 `raw/vdi`
- `mkfs/backend/file/raw` 和 `mkfs/backend/file/vdi` 仍然只是转调 `imgfmt` 的薄层
- `testcmd` 的 `vdi-*` 指令已经直打 `imgfmt_vdi_*`，但这些格式专项接口和通用主接口还没有被明确分层

如果继续沿着当前结构扩展 `vmdk/vhd/vhdx/qcow2`，会出现下面这些长期问题：

- 每个上层程序都要自己再做一遍格式分发
- `mkfs`、`rust-cli`、`tauri-client`、`storer` 会继续各自长出一层 `raw/vdi/vmdk/...` 薄层
- 通用 `file` 语义与格式专项管理接口混在一起，边界不清
- `imgfmt` 自己负责的“唯一正确打开路径”会被上层切碎
- `UUID`、修复、格式元数据边界容易再次外溢到业务层
- 后续新增格式时，旧的过渡桥和兼容壳会越来越难删

## 3. 工作内容

目标结构固定为：

```text
imgfmt/
  include/
    img/
      img_api.h
      img_status.h
      img_format.h
      img_io.h
      img_file.h
      img_open.h
    imgfmt/
      imgfmt_vdi.h
      imgfmt_raw.h
```

语义固定为：

- `include/img`
  - 放稳定、通用、格式无关的公开 SDK
  - 给所有上层程序直接使用
- `include/imgfmt`
  - 放格式专项或格式管理专项的公开扩展接口
  - 给 `testcmd`、修复工具、专项程序使用
  - 不作为普通业务层默认主入口
- 内部实现头不进入 `include/`，统一下沉到 `src/*/*.h`

统一打开入口的目标是：

- 新增 `img_file_open(...)`
- 输入：
  - `host_io`
  - 通用打开参数
  - 格式枚举或 `AUTO`
  - 可选格式专项创建参数
- 输出：
  - 统一 `img_file`
  - 可选的打开结果信息，如检测到的真实格式、是否做过安全修复
- 普通上层以后不再直接调用：
  - `imgfmt_raw_file_open(...)`
  - `imgfmt_vdi_file_open(...)`

safe repair 的目标口径是：

1. 读取原始 metadata
2. 在内存中构造格式上下文
3. 校验当前状态
4. 如果允许安全修复，则在内存中形成修复计划并应用到影子状态
5. 对影子状态再次做完整自检
6. 只有影子状态自洽，才真正写回 metadata
7. 写回成功后才向上层返回可用 `img_file`

上下层职责边界固定为：

- `imgfmt` 负责：
  - 镜像格式识别
  - 格式 header / table / map 解析
  - 盘语义大小计算
  - 逻辑偏移到宿主偏移映射
  - 打开阶段的格式校验
  - 打开阶段允许范围内的安全修复
  - 格式专项管理能力：
    - UUID
    - discard
    - compact
    - check / repair
- 上层程序负责：
  - 提供自己的 `img_io`
  - 决定打开哪一个宿主对象
  - 决定是否允许创建、是否允许安全修复
  - 基于统一 `img_file` 做分区、文件系统、协议或业务操作
- `mkfs` 不再负责：
  - 不再维护 `raw/vdi/xx` 多套 file 薄层
  - 不再自己做格式选择后的二次桥接
  - 不再关心 `UUID`、`VDI block map`、专项 repair 规则

这一轮工作内容按下面顺序推进：

1. 接口与目录重构
- 新建 `include/img`
- 拆分当前 `img_api/img_status/img_io/img_file` 到 `include/img`
- 新增 `img_format.h`
- 新增统一打开入口头，如 `img_open.h`
- 调整源码内部引用，避免继续把通用头放在 `imgfmt/` 目录下
- 给 `src/` 补内部头布局，明确内部实现不再借对公头充当内部共享头

2. 统一打开入口
- 定义统一格式枚举：
  - `AUTO`
  - `RAW`
  - `VDI`
  - 预留后续 `VMDK/VHD/VHDX/QCOW2`
- 定义统一打开参数：
  - 目标格式
  - 是否允许创建
  - 盘大小
  - 打开策略
  - 可选格式专项参数
- 落地 `img_file_open(...)`
- 首批接入：
  - `RAW`
  - `VDI`

3. safe repair 收口
- 把 `VDI` 打开路径整理为：
  - parse
  - validate
  - in-memory repair plan
  - repair self-check
  - commit
- 把显式 `vdi-check/vdi-repair` 与默认打开路径的 safe repair 口径对齐
- 明确默认 safe repair 允许什么，不允许什么

4. 调用方切换
- 先改 `imgfmt-testcmd`
  - `open raw/vdi` 改走统一 `img_file_open(...)`
  - `vdi-*` 指令继续保留为格式专项扩展接口
- 再改 `mkfs`
  - 去掉 `backend/file/raw`
  - 去掉 `backend/file/vdi`
  - 去掉 `main.c` 中按后缀做的过渡分发逻辑
  - 改为直接通过统一 `imgfmt` 接口拿到 `img_file`

5. 兼容层清理
- 评估 `imgfmt_raw.h`
- 评估 `imgfmt_vdi_file_open*` 是否保留为短期兼容层
- 删掉已经没有必要存在的旧桥接、旧包装和旧 include 路径

当前轮范围只收：

- `RAW` 和 `VDI`
- `include/img` / `include/imgfmt` 分层
- `imgfmt` 统一 `file` 打开入口
- `VDI` 打开阶段 safe repair 语义收口
- `mkfs` 切换到统一 `imgfmt` 打开入口

当前轮明确不做：

- `VMDK/VHD/VHDX/QCOW2` 正式接入
- 自动格式探测的复杂多格式签名库
- 跨宿主文件事务回滚
- 对所有历史 include 路径做长期兼容
- 文档正式归档到 `docs/projects/imgfmt/` 之前的全面重写

当前优先动作固定为：

1. 先补 `imgfmt` 新的对公头分层骨架与统一打开入口设计骨架
2. 保持 `RAW + VDI` 为首批唯一接入格式

风险与注意事项：

- `img_io_options` 当前夹带宿主程序语义，这一轮需要明确是否彻底移出核心公开 SDK
- `AUTO` 格式探测只适合已有文件；空文件创建必须显式指定格式
- safe repair 不能偷偷变成“高风险自动猜测修复”
- `testcmd` 的专项管理指令要继续保留，但不能反向定义普通业务主接口
- `mkfs` 切换统一入口后，`README` 和相关文档要同步改口

## 4. 开发原则约束

这一轮必须遵守下面这些开发原则。

### 4.1 极简核心原则

- 先把 `RAW + VDI + 统一打开入口` 跑通
- 不为未来格式提前做多余插件系统
- 不先做复杂自动注册框架

### 4.2 激进更新原则

- 旧的 `mkfs backend/file/raw|vdi` 过渡壳不作为长期结构保留
- 旧 include 组织如果已经妨碍演进，就直接替换
- 不维持“旧调用长期可用 + 新调用并行存在”的双轨设计

### 4.3 单一真实来源原则

- 打开时的真实格式判断、修复判断、最终可用 `img_file` 都由 `imgfmt` 唯一持有
- 上层不复制一份格式状态再自己维护
- `UUID`、布局、repair 决策不外溢到 `mkfs/partition/fs`

### 4.4 边界闸口原则

- 打开参数校验、组合约束、格式选择约束统一收在 `imgfmt` 打开入口
- `mkfs` 不再散落补格式组合判断
- safe repair 是否允许，也必须有唯一打开闸口

### 4.5 结构重构与层次依赖原则

- 重构目标不是新增一层 wrapper，而是删掉上层重复分发
- 目录层次要直接表达：
  - 通用公开接口
  - 格式专项公开接口
  - 内部实现
- `src/raw`、`src/vdi` 这类稳定前缀目录继续保留并加强，不回退到平铺文件

### 4.6 删除优先原则

- 优先删除 `mkfs` 内部对 `raw/vdi` 的过渡薄层
- 优先删除已经被统一入口替代的旧打开路径
- 不保留“也许以后还会用”的旧桥接

### 4.7 测试覆盖原则

- 改统一打开入口时，至少补：
  - `RAW` 打开
  - `VDI` 打开
  - 新建 `VDI`
  - 现有 `VDI` 重新打开
  - safe repair 成功 / 拒绝窗口
- `mkfs -> VirtualBox -> testcmd` 这条闭环继续作为高价值联测

### 4.8 文档跟随实现原则

- 临时 `todo` 跟随当前唯一推进目标
- 结构一旦切换完成，正式文档必须同步收束
- 不保留“过渡期旧结构说明”作为长期文档主线
