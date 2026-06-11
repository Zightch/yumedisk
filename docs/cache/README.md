# Cache

## 定位

`docs/cache` 是当前 `NetworkMedia` 缓存设计的正式入口。

当前版本只覆盖权威侧 `rw` 缓存，`ro` 继续直通，不做缓存。

![NetworkMedia 缓存结构](./network-media-cache-structure.svg)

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
      -> resident
      -> temp
   -> DiskSession / AtIo
```

这里的边界先收紧为 5 条：

- `mux` 只负责复用和分流，不负责对齐、拼接、裁剪，也不负责 `60KiB` 协议拆片
- `cache` 左侧直接接 `BackendRust`，接受任意起始字节和任意长度
- `cache` 第一层先做触达块计算，把字节请求映射成当前配置块大小下的逻辑块列表
- `cache` 第二层由 resident 负责 `2Q`、dirty、pending patch 和 miss 裁决
- `temp` 位于 resident 后侧，只承接 snapshot / spill / flush，不是所有前台请求的必经层
- `cache` 右侧面对 `DiskSession`，只产出按当前配置块大小对齐、固定块大小的 `read_at/write_at`
- `DiskSession` 继续作为远端 I/O 通道，并在内部吸收共享数据面的单次 `60KiB` 限制

## 文档目录

- [SDK 文档](../../cache/cache-SDK文档.md)
- [主要组件](./components.md)
- [使用模型](./usage-model.md)
- [缓存策略](./cache-strategy.md)
- [逻辑策略](./logic-policies.md)

## 当前固定口径

- 只缓存 `rw`；`ro` 继续直通
- 块大小由 `CacheConfig.block_size_bytes` 配置；当前上层建议值可以设为 `32 KiB`
- `temp` 当前正式支持 `file` 和 `memory` 两种 backend
- resident 使用 `2Q = FIFO + LRU`
- dirty 数据离开 resident 前，必须先落 temp
- 单盘 temp 根目录建议为 `<system temp>/yumedisk-network-media/<server_addr>/<remote_disk_id>/`
- 同一块同一时刻只允许一个 resident-temp flush snapshot
- `temp_slots` 同时约束 temp live 数和 temp in-flight 数
- clean eviction 直接丢弃，不进入 temp
- spilled dirty 再次被前台碰到时，固定收成 wait-for-flush，不再从 temp rehydrate
- miss 需要 dirty eviction 且 temp 已满时，前台请求必须阻塞
