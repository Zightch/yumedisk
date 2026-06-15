# data-plane

这里定义共享数据面的正式消息与失效事实。

固定范围：

- `SessionDescribe`
- `ReadAt`
- `WriteAt`
- `SessionDataChangedNotice`
- `SessionCloseNotice`

这里只定义消息语义和状态语义，不定义宿主内的 cache、cleanup 或 runtime 结构。
