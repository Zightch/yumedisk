# cache

`cache` 是独立子项目，不属于 `network` 协议文档域。

它负责独立的字节级缓存与块调度，文档归属固定在 `projects/cache/`。

## 定位

当前版本只覆盖 `rw` 缓存，`ro` 继续直通，不做缓存。

整体结构固定为：

```text
Upper runtime <-> Media user
             -> cache
                -> mux
                -> resident
                -> temp
             -> AtIo
```

## 索引

- [主要组件](./components.md)
- [使用模型](./usage-model.md)
- [缓存策略](./cache-strategy.md)
- [逻辑策略](./logic-policies.md)

## 当前固定口径

- 只缓存 `rw`；`ro` 继续直通
- `mux` 只负责复用和分流，不负责对齐、拼接或裁剪
- `cache` 左侧接受任意起始字节和任意长度
- `cache` 第一层先做触达块计算，把字节请求映射成当前配置块大小下的逻辑块列表
- `cache` 第二层由 resident 负责 `2Q`、dirty、pending patch 和 miss 裁决
- `temp` 位于 resident 后侧，只承接 snapshot / spill / flush，不是所有前台请求的必经层
- `cache` 右侧只产出按当前配置块大小对齐、固定块大小的 `read_at/write_at`

## 说明

如果需要看 `NetworkMedia` 挂载后的公共数据路径结构，请转到：

- [network-media](../../public/network-media/README.md)
