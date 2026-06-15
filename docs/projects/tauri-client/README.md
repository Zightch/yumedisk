# tauri-client

这里放 `windows/tauri-client` 自己的 UI、宿主和网络盘实现规则。

## 索引

- [网络实现](./network.md)
- [UI 设计](./ui-design.md)
- [UI 规范](./ui-guidelines.md)
- [Element 覆写约束](./element-overrides.md)

## 边界

- 协议字段和网络时序进入 `docs/protocols/network/`
- `tauri-client` 只收口桌面宿主、UI 和本地 runtime 规则
- 与其他宿主共享的公共介质结构进入 `docs/public/network-media/`
