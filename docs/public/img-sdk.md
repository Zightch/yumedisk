# img-sdk

## 1. 定位

这份文档同时描述两侧：

- 左侧 `file` 层对上提供的盘语义能力
- 右侧 `img_io` 吃掉的宿主 I/O 契约

这里的固定结构是：

```text
上层程序
  -> img_file
  -> img_io
  -> 宿主文件 / 平台 I/O
```

其中：

- `img_file` 是盘语义 / 镜像文件语义层
- `img_io` 是宿主 I/O 契约层

适用对象包括但不限于：

- `mkfs`
- `rust-cli`
- `tauri-client`
- `storer`

这些程序都可以各自提供自己的 `img_io` 实现，再交给自己的 `file` 层或后续 `imgfmt` 使用。

## 2. 结构

固定结构为：

```text
上层程序
  -> img_file
  -> img_io
  -> 宿主文件 / 平台 I/O
```

这里要明确：

- `img_file` 和 `img_io` 都是对公泛化接口名
- 各程序可以有自己的实现文件和自己的上下文对象
- 但左右两侧暴露和消费的能力语义应保持一致

公开头分层固定为：

- `include/img`
  - 通用、格式无关、稳定的公开 SDK
- `include/imgfmt`
  - 格式专项公开扩展
  - 当前主要承载 `VDI` 的专项参数和管理接口

普通业务层默认只直接依赖 `include/img`。

`imgfmt` 的格式专项正式文档入口固定收在：

- [imgfmt 总览](../projects/imgfmt/imgfmt.md)
- [VDI](../projects/imgfmt/vdi.md)

## 3. 接口表

### 3.1 左侧 `img_file`

`img_file` 对上提供的能力应固定为：

- `read_at`
- `write_at`
- `fill_range`
- `flush`
- `close`
- `size_bytes`

它代表盘语义空间。

对上层来说：

- 可以按任意偏移读写
- 可以按任意范围填充
- 不需要直接理解底下是 raw、vmdk、vhd 还是别的格式

### 3.2 右侧 `img_io`

`img_io`

字段：

- `context`
- `size_bytes`
- `read_at`
- `write_at`
- `fill_range`
- `resize`
- `flush`
- `close`

### 3.3 格式枚举

核心公开层应有统一格式枚举，例如：

- `IMG_FORMAT_AUTO`
- `IMG_FORMAT_RAW`
- `IMG_FORMAT_VDI`
- 以及后续扩展格式

它的职责是表达“要打开哪一种 `file` 语义”，而不是表达宿主文件如何被程序打开。

### 3.4 统一打开入口

核心公开层应有统一 `file` 打开入口，例如：

- `img_file_open(host_io, options, out_file, out_result)`

其中 `options` 至少应包含：

- `format`
- `open_flags`
- `create_disk_size_bytes`
- `format_options`
- `format_options_size`

`open_flags` 这一层只表达通用语义，例如：

- `create if empty`
- `safe repair`

`format_options` 用来承载格式专项参数，例如：

- `IMG_FORMAT_VDI` 时可传 `imgfmt_vdi_file_options`

当前口径固定为：

- `raw` 没有单独的公开打开函数
- `raw` 也没有单独的格式专项公开头
- `RAW` 和 `VDI` 都统一走 `img_file_open(...)`

宿主文件路径、如何新建本地文件、是否允许“存在即报错”等行为，不属于核心公开 SDK，而属于各程序自己的 `img_io` 打开层。

### 3.5 函数

- `img_io_read_at(io, offset, data, length)`
- `img_io_write_at(io, offset, data, length)`
- `img_io_fill_range(io, offset, length, value)`
- `img_io_resize(io, size_bytes)`
- `img_io_flush(io)`
- `img_io_close(io)`

## 4. 参数表

### 4.1 左侧 `img_file` 语义参数

#### `offset`

- 类型：`uint64_t`
- 含义：盘语义空间中的起始字节偏移

#### `length`

- 类型：`size_t` 或 `uint64_t`
- 含义：盘语义空间中的访问长度

#### `size_bytes`

- 类型：`uint64_t`
- 含义：当前盘语义空间大小

### 4.2 右侧 `img_io` 契约参数

#### `offset`

- 类型：`uint64_t`
- 含义：访问起始字节偏移
- 范围：必须位于当前合法区间内

#### `length`

- 类型：`size_t` 或 `uint64_t`
- 含义：访问长度
- 范围：必须保证 `offset + length <= size_bytes`

#### `size_bytes`

- 类型：`uint64_t`
- 含义：当前宿主文件逻辑大小
- 约束：当前合法访问区间固定为 `[0, size_bytes)`
- 特例：`size_bytes == 0` 时，读写必须直接拒绝

#### `value`

- 类型：`uint8_t`
- 含义：`fill_range` 使用的填充值

## 5. 取值与返回语义

当前通用返回口径使用 `mkfs_status` 这类状态码只是现状实现方式。

真正应该固定的是语义：

- 成功：操作完成
- `invalid argument`：空指针、非法长度、非法目标大小等
- `layout error`：访问越界或范围非法
- `io error`：宿主平台读写失败
- `no memory`：分配失败
- `not implemented`：当前实现未提供某项能力

## 6. 核心逻辑

### 6.1 左侧 `img_file` 逻辑

左侧 `img_file` 对上提供的是盘语义。

这意味着：

- 上层只关心逻辑偏移和逻辑长度
- 上层不直接面对宿主文件布局
- 上层不直接面对宿主平台 API
- `img_file` 自己负责把逻辑空间映射到右侧 `img_io`

如果上层使用的是统一打开入口，则还应满足：

- 上层只表达目标格式和打开策略
- 具体 `raw/vdi/...` 的加载逻辑由 `imgfmt` 自己决定
- 格式自检和允许范围内的安全修复也由 `imgfmt` 负责

### 6.2 右侧 `img_io` 范围逻辑

`img_io` 的合法访问区间始终是：

```text
[0, size_bytes)
```

因此：

- `read_at`
- `write_at`
- `fill_range`

都只能访问这个区间内的数据。

任何越界访问都必须直接失败，不能偷偷扩容。

### 6.3 变更逻辑

`resize(target_size)` 只做尾部变更，目标值就是最终绝对大小。

固定语义：

- 不能做中间插入
- 不能做中间删除
- 不能替上层搬数据
- 变大还是变小由 `img_io` 自己根据旧 `size_bytes` 判断
- 成功后 `size_bytes` 立即更新
- `target_size == 0` 合法，表示进入空文件状态

### 6.5 填充逻辑

`fill_range` 是按字节值填充，不限定为清零。

因此：

- 清零只是 `value = 0`
- 需要 `0xFF` 或其他固定值时也应走同一接口

## 7. 常见坑

- 不要把左侧 `img_file` 和右侧 `img_io` 混成一个层。
- 不要把 `img_io` 当成镜像格式层。
- 不要让上层直接依赖右侧宿主文件细节。
- 不要把宿主文件路径、创建策略、平台文件行为塞进核心 `img_io` SDK 头里。
- 不要让每个上层程序都自己再分发一次 `raw/vdi/vmdk/...`。
- 不要在 `write_at` 越界时自动扩容。
- 不要把变更做成“帮上层保数据”的智能层。
- 不要假设 `resize` 后新增区间一定已经被完整慢速填充。
- 不要让 `size_bytes` 在 `resize` 成功后保持旧值。
- 不要把 `fill_range` 错收成“只能清零”。
- 不要把 `size_bytes == 0` 当成可直接读写的正常文件。

## 8. 用法示意

```text
上层程序
  -> 调用 img_file 的盘语义接口
  -> img_file 再调用右侧 img_io
  -> 程序自己的 img_io 实现
  -> 程序自己的宿主文件 API
```

如果只看右侧：

```text
程序自己的 file / imgfmt
  -> 调用 img_io_read_at / write_at / resize / flush
  -> 程序自己的 img_io 实现
  -> 程序自己的宿主文件 API
```

最小调用顺序示意：

1. 程序创建自己的 `img_io` 实现对象
2. 上层拿到 `img_io*`
3. 上层通过统一 `img_file_open(...)` 拿到 `img_file`
4. 上层按范围语义发起读写 / 填充 / 扩缩容
5. 完成后调用 `flush`
6. 最后调用 `close`
