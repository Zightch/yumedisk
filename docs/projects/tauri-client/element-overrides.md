# Tauri Client UI：Element Plus 承载与覆写点

本文只记录 `windows/tauri-client` 当前对 Element Plus 的实际覆写点和对应文件。覆写原则、接管边界、局部实现规则和扩展顺序统一见 [UI 规范第 15 节](./ui-guidelines.md#15-element-覆写补充约束)。

## 当前覆写点

| 区域 | Element 承载 | 覆写位置 | 约束 |
| --- | --- | --- | --- |
| 主题令牌与全局桥 | 主题变量、基础面 | `src/shared/styles/tokens.css`、`src/shared/styles/element.css` | 全局桥只做变量映射和少量基础面修正 |
| 页面骨架 | `el-container` / `el-header` / `el-main` | `src/shared/styles/layout.css` | 强制覆盖只用于统一页面壳 |
| 顶部栏与会话状态 | `el-button` / `el-icon` / `el-dialog` | `src/shared/styles/header.css` | 保留按钮语义，局部样式实现状态 pill |
| 磁盘列表 | `section` / `div` / `el-scrollbar` / `el-skeleton` / `el-alert` / `el-empty` | `src/shared/styles/listPanel.css` | 列表容器由原生 `section` / `div` 承载，滚动问题在布局层解决 |
| 磁盘卡片 | `el-button` | `src/shared/styles/diskCard.css` | 挂载 / 拔出 / loading / invalid 按业务语义接管 |
| 对话框 | `el-dialog` / `el-tabs` / `el-form` | `src/shared/styles/dialogs.css` | Tabs 接管局限在 `app-dialog-tabs` |
| 设置页 | `ElCard` / `ElScrollbar` / `ElRadioGroup` / `ElRadioButton` | `src/shared/styles/settingsPage.css` | Chip 单选只在局部组 class 内接管 |

## 使用方式

- 新增或修改 UI 时先按 [UI 规范第 11 节](./ui-guidelines.md#11-第十原则新功能-ui-的实现流程) 判断是否需要覆写。
- 只在表中对应局部文件内增加规则；需要新增覆写区域时，先补本表再写样式。
- 颜色、尺寸和主题差异回到 `tokens.css`，不在 feature 内写例外分支。
