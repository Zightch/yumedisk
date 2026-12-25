# imgfmt 草案

> 状态：已作废（2026-12-25）。原 `imgfmt` 子项目和左右回调模型不再沿用；本文只保留
> 原文用于追溯，当前执行依据见
> [`docs/tmp/todo-mkfs-img-plugin.md`](../../todo-mkfs-img-plugin.md) 和
> [归档说明](./README.md)。

## 1. 定位

`imgfmt` 是后续共享的镜像格式 `file` 层，目标是给 `mkfs`、`rust-cli`、`tauri-client`、`storer` 复用同一套盘语义。

各程序各自提供自己的 `io` 层，`imgfmt` 只吃这些 `io` 接口。

命名上：

- 对公泛化接口继续使用 `img_*`
- `imgfmt` 子项目内部实现统一使用 `imgfmt_*`

## 2. 分层

固定两层：

```text
上层 -> file -> io(各程序自带)
```

## 3. 左侧 file

`file` 负责镜像格式语义，向上提供：

- 任意偏移读
- 任意偏移写
- 任意范围填充
- flush

它不直接处理宿主文件 API，只处理格式自己的地址映射、元数据和布局。
它通过右侧 `io` 读取/写入/扩缩容/flush。

## 4. 右侧 io

`io` 由各个程序自己提供，向 `imgfmt` 传入：

- 任意偏移读
- 任意偏移写
- 任意范围填充
- 尾部扩容
- 尾部减容
- flush

它只管宿主文件大小和范围，不管任何镜像格式元数据。

## 5. 约束

- `io` 的合法区间始终是 `[0, size)`。
- 越界读写直接失败。
- 扩容只做尾部扩容。
- 减容只做尾部裁剪。
- 需要搬数据时，由 `file` 自己决定并完成。
- `fill` 语义是按字节值填充，不只限于清零。

## 6. 当前目标

- `mkfs` 先继续保留 raw 的最小流程。
- 后续格式能力统一进 `imgfmt` 的 `file` 层。
- `mkfs`、`rust-cli`、`tauri-client`、`storer` 都只复用这层 `file`，并各自提供自己的 `io`。
- 当前为了尽快验证左右接口和静态链接，`raw` 也先进入 `imgfmt`。
- 后续是否继续保留 `raw` 在 `imgfmt`，等其他格式逐步实现后再决定。

## 7. 实现目标格式

`imgfmt` 后续目标统一承载以下镜像格式的 `file` 层实现：

- `raw`
- `vdi`
- `vhd`
- `vmdk`
- `qcow2`
- `vhdx`

其中：

- `raw` 当前作为最小验证格式，负责把逻辑偏移直接映射到底层 `img_io`
- `vdi`、`vhd`、`vmdk`、`qcow2`、`vhdx` 后续负责各自的格式元数据、地址映射、必要扩缩容编排和 flush

## 8. 建议实现顺序

从易到难，当前建议顺序固定为：

1. `vdi`
2. `vhd`
3. `vmdk`
4. `qcow2`
5. `vhdx`

这样排的原因是：

- `vdi` 结构相对直接，第一版最容易做出可走通的流程
- `vhd` 规格更老、更小，动态盘映射关系比 `qcow2/vhdx` 简单
- `vmdk` 官方生态价值更高，但类型分支多，第一版必须严格限定范围
- `qcow2` 需要处理 `L1/L2 + refcount`，比前面三者更重
- `vhdx` 元数据、日志和一致性要求最重，应最后做

## 9. 各格式草案范围

### 9.1 `vdi`

建议作为第一个格式实现。

第一阶段建议只做：

- 单文件
- base disk
- 动态分配
- 不做快照链
- 不做差分父盘

主要原因：

- 头部和块映射结构相对集中
- 读写路径容易先走通最小路径
- 适合作为 `imgfmt file` 层第一块格式验证

### 9.2 `vhd`

建议作为第二个实现。

第一阶段建议只做：

- 单文件
- dynamic disk
- base disk
- 不做 differencing disk
- 不做 fixed + dynamic 以外的额外分支扩展

主要原因：

- 动态 `vhd` 的 block allocation table 相对清晰
- 官方资料和外部兼容性都比较成熟
- 比 `vdi` 稍重，但仍然适合较早进入

### 9.3 `vmdk`

建议作为第三个实现，但第一阶段必须严格限定范围。

第一阶段建议只做：

- 单文件
- `VMware` 可直接使用
- `Workstation / Fusion`
- hosted 日常单机 VM
- hosted base disk
- `monolithicSparse`
- 自包含单盘内容
- 不做 parent chain
- 不做 snapshot / redo log
- 不做 multi-extent
- 不做 split sparse / split flat
- 不做 stream optimized
- 不做 `vmfsFlat / vmfsSparse / vmfsThin`

当前阶段运行时语义固定为：

- `img_file` 构造完成后，资源冻结
- 不允许 `img_file` 运行期新增 extent 文件
- 不允许 `img_file` 运行期新增 parent chain
- 打开阶段所有资源补全都只能在 `img_res_checker` 内完成

拒绝：

- 任何需要找父盘的 `vmdk`
- 任何多文件布局
- 任何只保存增量变化而不是完整盘内容的链式盘
- 任何 `twoGbMaxExtentSparse`
- 任何 `ESXi` 主路径盘型

主要原因：

- `vmdk` 类型分支非常多
- 如果不严格限定范围，第一版会直接掉进 descriptor / extent / parent / snapshot 复杂度
- 当前 `img_io` 右侧只有单文件宿主对象，天然更适合单文件自包含 `vmdk`
- `Workstation / Fusion` 的 hosted 日常主路径里，`monolithicSparse` 足以作为第一阶段的实现范围
- `twoGbMaxExtentSparse` 虽然本身是有效能力，但它会引入运行期新增 extent 文件的问题，不适合作为第一阶段

### 9.4 `qcow2`

建议作为第四个实现。

第一阶段建议只做：

- 单文件
- base image
- 常规 cluster 映射
- 不做 backing file
- 不做 snapshot 管理能力
- 不做高级压缩与额外兼容分支

主要原因：

- `qcow2` 除地址映射外，还需要处理 refcount 体系
- 扩容、分配、一致性都比前面三者更复杂
- 更适合在 `imgfmt` 基础能力就绪后再做

### 9.5 `vhdx`

建议最后实现。

第一阶段建议只做：

- 单文件
- base disk
- 最小可互通动态盘
- 不做 differencing chain
- 不做高级元数据扩展

主要原因：

- `vhdx` 除数据块映射外，还有更重的 metadata 区和日志一致性要求
- 设计上明显比 `vhd` 更现代，但第一版实现成本也最高
- 应该建立在前面格式、公共工具函数和 flush 策略都就绪后再进入

## 10. 当前建议

如果以“尽快把 `imgfmt` 从 `raw` 推进到第一个实际格式”为目标，建议优先做：

- 工程最容易先实现：`vdi`
- 对外生态更强但稍复杂：`vhd`

如果以“尽快对接 `VMware` 生态”为优先级，则：

- 可以直接切 `vmdk`
- 但必须把第一阶段范围锁死在 `Workstation / Fusion + monolithicSparse`
- 不能一开始就尝试覆盖 `vmdk` 全类型
- 同时把 `img_file` 构造后的资源冻结写成当前阶段硬性约束
