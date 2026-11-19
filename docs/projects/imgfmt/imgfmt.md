# imgfmt

## 1. 定位

`imgfmt` 是独立子项目，负责共享镜像格式 `file` 层。

固定定位：

- 纯 `C`
- 纯计算层
- 不依赖宿主平台文件 API
- 不依赖特定编译器
- 不依赖特定操作系统
- 不产出 `exe`
- 只产出静态库和动态库

它的目标是让以下程序复用同一套镜像格式能力：

- `mkfs`
- `rust-cli`
- `tauri-client`
- `storer`

`imgfmt` 的格式文档入口收在：

- [imgfmt 总览](./README.md)
- [VDI](./vdi.md)

## 2. 分层

固定分层为：

```text
上层程序
  -> imgfmt(file)
  -> 程序自带 img_io
  -> 宿主文件 / 平台 I/O
```

这里要说明：

- `imgfmt` 只负责 `file`
- `img_io` 由各程序自己实现
- `imgfmt` 自己决定格式识别、格式加载、格式修复和盘语义映射

公开接口分两层：

- `include/img`
  - 通用、格式无关的公开 SDK
  - 上层程序默认只依赖这一层
- `include/imgfmt`
  - 格式专项公开扩展
  - 当前主要是 `VDI` 的参数和管理接口

内部实现按格式和职责收在 `src/` 下：

- `src/img/`：通用文件与 I/O 封装、统一打开入口
- `src/raw/`：RAW 格式实现
- `src/vdi/`：VDI 头、探测、布局、读写、修复和 compact
- 内部实现头不进入公开目录，随实现放在对应子目录。

## 3. 命名策略

命名分两层：

- 对公泛化接口使用 `img_*`
- `imgfmt` 子项目内部实现签名使用 `imgfmt_*`

例如：

- 对公 `img_io`
- 对公 `img_file`
- 对公 `img_file_open`
- 内部 `imgfmt_raw_open`
- 内部 `imgfmt_vdi_open_with_options`

## 4. 当前格式范围

当前已接入：

- `RAW`
- `VDI`

后续目标：

- `VMDK`
- `VHD`
- `VHDX`
- `QCOW2`

当前 `RAW` 的角色固定为：

- 作为统一 `img_file_open(...)` 的基础格式之一
- 不再单独公开 `raw` 专项打开接口
- 不再保留 `raw` 专项公开头

当前 `VDI` 的能力说明和修复范围固定为：

- [VDI](./vdi.md)

## 5. 对上接口

`imgfmt` 对上提供盘语义接口，固定方向包括：

- 任意偏移读
- 任意偏移写
- 任意范围填充
- flush
- 关闭
- 查询逻辑大小

打开路径固定为：

- 上层统一调用 `img_file_open(host_io, options, out_file)`

当前约定固定为：

- `img_file_open(...)` 是唯一公开打开入口
- 上层不再自己分发 `raw/vdi/...`
- `RAW` 和 `VDI` 都通过统一打开入口获得 `img_file`
- `format_options` 用来承载格式专项创建参数
  - 例如 `IMG_FORMAT_VDI` 时使用 `imgfmt_vdi_file_options`

`VDI` 的专项公开接口只处理已经打开后的管理能力，例如：

- `imgfmt_vdi_file_get_info`
- `imgfmt_vdi_file_get_uuids`
- `imgfmt_vdi_file_set_uuids`
- `imgfmt_vdi_file_regenerate_uuids`
- `imgfmt_vdi_file_check_and_repair`
- `imgfmt_vdi_file_discard_range`
- `imgfmt_vdi_file_compact`

## 6. 对右侧 io 契约

`imgfmt` 右侧只消费程序传入的 `img_io` 契约。

需要的能力包括：

- 任意偏移读
- 任意偏移写
- 任意范围填充
- 尾部 `resize`
- flush

固定约束：

- 越界读写直接失败
- `imgfmt` 不替上层偷偷扩容
- `imgfmt` 不负责默认宿主 `io` 实现

## 7. 当前打开与修复约定

当前统一打开入口已支持：

- 显式 `RAW`
- 显式 `VDI`
- `AUTO` 对现有文件做最小格式识别
- `create if empty`
- `safe repair`

当前 `AUTO` 的适用范围固定为：

- 只适合已有文件
- 空文件创建必须显式指定格式

当前 `VDI` safe repair 的行为约定固定为：

- 打开阶段先完成格式校验
- 仅在允许范围内应用安全修复
- 修复完成后再返回可用 `img_file`

这一轮只固定行为约定，不继续为了形式再拆一层公开结构。

也就是说：

- 当前 `VDI` safe repair 仍收在 `vdi` 模块内部实现
- 只要“先校验、再修复、再写回、失败则报错”的行为约定成立，就不额外引入新的公开抽象

## 8. 产物

子项目固定产出：

- 静态库
- 动态库

固定不产出：

- 命令行工具
- 后台程序
- 非测试用途的独立可执行程序

## 9. 当前实现状态

当前已实现：

- `include/img` 通用 SDK
- `img_file_open(...)` 统一打开入口
- `RAW` 打开
- `VDI` 打开
- `VDI` 创建
- `VDI` UUID 管理
- `VDI` safe repair
- `VDI` discard
- `VDI` compact

当前已经走通的流程包括：

- `mkfs` 新建并格式化 `RAW`
- `mkfs` 新建并格式化 `VDI`
- `VirtualBox` 挂载并写入 `VDI`
- `imgfmt-tests` 重新打开并读取 `VDI`

## 10. 约束

- 代码必须保持纯 `C`
- 代码必须保持纯计算层
- 不把 `FILE*`、句柄、socket 之类平台对象暴露到公共 `file` 层
- 不让 `imgfmt` 偷偷接管宿主 `io`
- 不重新引入“旧公开 open 接口 + 新统一入口”双轨结构
