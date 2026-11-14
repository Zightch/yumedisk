# network-media 结构

## 定位

`network-media` 是网络盘公共介质层。

它承接“挂载后的网络盘如何在本地形成一个统一介质视图”这件事，主要包括：

- `NetworkMedia`
- `DiskSession`
- `cache`
- `AtIo`

## 当前主结构

```text
BackendRust / host runtime
  -> NetworkMedia
     -> cache
     -> AtIo
     -> DiskSession
```

## 对象职责

### `NetworkMedia`

表示真正挂到 backend 的网络盘介质视图。

它负责：

- 实际容量范围判断
- 只读语义承载
- 选择直通路径或缓存路径
- 接受任意起始字节和任意长度，不做对齐、拼接、裁剪
- 持有 invalidation handler

它不负责：

- 认证
- 建连
- heartbeat
- 自动重连
- 宿主级 cleanup 编排

### `DiskSession`

表示一条已打开的网络盘会话。

它负责：

- `SessionDescribe`
- `ReadAt`
- `WriteAt`
- 在发单次共享数据面请求前吸收 `60KiB` 拆片限制
- `Close`

### `cache`

负责：

- 触达块计算
- resident
- dirty
- temp
- flush

### `AtIo`

负责把右侧请求收成固定块 I/O。

## 当前约定

- `rw` 走 `cache`
- `ro` 继续直通 `DiskSession`
- `DiskSession` 继续只是远端 I/O 通道，不感知上层缓存细节
- `temp` 文件只归 `cache` 管
- `rust-cli` 和 `tauri-client` 各自实现一份 `NetworkMedia`，结构一致，代码不共享。这是当前允许的重复：两边的宿主生命周期和诊断注册不同，抽共享 crate 会把宿主差异带进公共层。修改一份时必须同步另一份，并跑两边网络盘挂载、读写和缓存开关测试
- cache 默认值、quiesce 超时和 temp 根目录名只从 `cache` crate 的 `NetworkCacheDefaults`、`NETWORK_QUIESCE_TIMEOUT`、`NETWORK_TEMP_ROOT_NAME` 获取，两个宿主不再各写一套常量

## 结构图

![network-media 结构](./cache-structure.svg)
