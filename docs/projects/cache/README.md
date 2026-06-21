# Cache

## 定位

`docs/projects/cache` 是当前 `NetworkMedia` 缓存设计的正式入口。

当前版本只覆盖权威侧 `rw` 缓存，`ro` 继续直通，不做缓存。

![NetworkMedia 缓存结构](../../public/network-media/cache-structure.svg)

缓存仍然落在 `NetworkMedia` 内部，整体结构固定为：

```text
BackendRust <-> NetworkMedia <-> DiskSession
                    |
                    +-> mux
                    +-> cache
```

其中 `rw` 路径里，`cache` 自身的内部主结构再收成一条固定主线：

```text
BackendRust
   -> cache
      -> 触达块计算
      -> orchestration
      -> cache state
      -> resident
      -> temp
   -> DiskSession / AtIo
```

这里的边界先收紧为 7 条：

- `mux` 只负责复用和分流，不负责对齐、拼接、裁剪，也不负责 `60KiB` 协议拆片
- `cache` 左侧直接接 `BackendRust`，接受任意起始字节和任意长度
- `cache` 第一层先做触达块计算，把字节请求映射成当前配置块大小下的逻辑块列表
- `cache/orchestration` 负责 planning、前台推进、worker 推进和 completion 状态迁移提交
- `cache/state` 负责组合 resident、temp lifecycle catalog、waiter 和 action 类型
- resident 只负责 `2Q`、dirty、pending patch、loading/ready 等本层状态
- `temp` 位于 resident 后侧，主要承接 snapshot / spill / flush；resident miss 命中活着的 `spilled_dirty` 时，也可以临时从 `temp` 取数
- `cache` 右侧面对 `DiskSession`，只产出按当前配置块大小对齐、固定块大小的 `read_at/write_at`
- `DiskSession` 继续作为远端 I/O 通道，并在内部吸收共享数据面的单次 `60KiB` 限制

## 文档目录

- [主要组件](./components.md)
- [使用模型](./usage-model.md)
- [行为模型](./behavior-model.md)：描述前台读写、miss、淘汰和 flush 的对外可见行为
- [阻塞模型](./blocking-model.md)：描述当前阻塞链、放行边界和 worker 跳过口径
- [运行约束](./runtime-constraints.md)：描述 temp、slot、worker、reader token 等内部实现约束
- [性能指标](./perf.md)

## 当前固定口径

- 只缓存 `rw`；`ro` 继续直通
- 块大小由 `CacheConfig.block_size_bytes` 配置；当前上层建议值可以设为 `32 KiB`
- `temp` 当前正式支持 `file` 和 `memory` 两种 backend
- resident 使用 `2Q = FIFO + LRU`
- dirty 数据离开 resident 前，必须先落 temp
- 单盘 temp 根目录建议为 `<system temp>/yumedisk-network-media/<server_addr>/<remote_disk_id>/`
- 同一块同一时刻只允许一个 resident-temp flush snapshot
- `temp_slots` 当前约束 `Alive temp` 数和计入 slot 的 temp in-flight 数；`DeadPendingDelete` 和 delete 收尾不占 slot
- clean eviction 直接丢弃，不进入 temp
- `spilled_dirty(Alive)` 再次被前台碰到时，允许直接从 `temp` 取数；`read miss` 不安装 resident，`write miss` 会从 `temp` 取完整块后安装 resident 再 patch
- miss 需要 dirty eviction 且 temp 已满时，前台请求必须阻塞
- 后续性能回归见 [性能指标](./perf.md)
