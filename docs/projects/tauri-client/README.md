# tauri-client

这里放 `windows/tauri-client` 自己的 UI、宿主和网络盘实现规则。

## 索引

- [结构与开发约定](./structure.md)
- [诊断日志使用与发布验证](./diagnostics.md)
- [浏览器导入协议](./browser-import.md)
- [网络实现](./network.md)
- [Tauri 命令接口](./commands.md)
- [UI 设计](./ui-design.md)
- [UI 规范](./ui-guidelines.md)
- [Element 覆写约束](./element-overrides.md)
- [前端测试范围](./testing.md)

## 范围

- 协议字段和网络时序进入 `docs/protocols/network/`
- `tauri-client` 只处理桌面宿主、UI 和本地 runtime 规则
- 目录组织、命名规范、分层依赖与前后端职责约定见 [结构与开发约定](./structure.md)
- 与其他宿主共享的公共介质结构进入 `docs/public/network-media/`
- YDDR 框架装载、运行时和发布校验见 [诊断日志](./diagnostics.md)
- 浏览器导入的 URI 解析、主实例投递和预览队列见 [浏览器导入协议](./browser-import.md)
