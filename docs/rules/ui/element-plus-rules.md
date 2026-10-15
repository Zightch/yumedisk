# Element Plus 规则

这是全项目范围内的长期 UI 规范，不只服务于 `tauri-client`。

## 1. 第一法则：能用 Element 就不用手写

每当准备写原生 `div/button/input` 加大量自定义样式时，先判断 Element Plus 是否已经提供对应的结构、交互语义或状态能力。

常见优先映射：

- 页面骨架：`el-container` / `el-header` / `el-main` / `el-aside`
- 响应式栅格：`el-row` / `el-col`
- 空态：`el-empty`
- 加载态：`el-skeleton` / `v-loading`
- 确认：`el-popconfirm` / `ElMessageBox`
- 轻提示：`ElMessage` / `ElNotification`
- 弹层：`el-dialog` / `el-drawer`
- 标签：`el-tag` / `el-badge`

## 2. 第二法则：先保证语义和行为，再追求视觉

- 主动作按钮优先是 `el-button`
- 禁用态优先使用 `disabled`
- 加载态优先使用 `loading`
- 表单优先使用 `el-form` 体系
- 选项切换优先使用 `el-radio-group` / `el-tabs`

不允许为了“看起来像”而牺牲控件的可预期行为。

## 3. 第三法则：布局优先级固定

布局优先级如下：

1. `el-container/el-aside/el-main/el-header/el-footer`
2. `el-row + el-col`
3. `flex + gap`
4. `margin / padding`
5. `position: sticky`
6. `position: fixed / absolute`

固定约束：

- 页面级布局优先使用 `el-container`
- 禁止用 `calc(100% - Xpx)` 做主布局
- 禁止每个页面重复写侧边栏偏移
- 侧边栏宽度优先用组件属性控制

## 4. 第四法则：颜色与尺寸优先变量化

- 禁止散落硬编码主色、文字色、边框色
- 优先使用 `--el-*` 变量和项目 token
- 圆角、阴影、过渡时长也应优先走 token

允许例外：

- 终端或代码编辑器固定配色
- 第三方组件内部无法覆盖的颜色
- 渐变色起止值无法直接用变量表达

例外必须写明原因。

## 5. 第五法则：复写顺序固定

1. 先用 Element 默认结构
2. 再用项目 token 调整全局视觉语义
3. 再用变量桥接 Element
4. 最后才做局部接管

## 6. 第六法则：局部接管必须限定范围

允许：

- 在具体的局部 class 范围内做必要覆写
- 为某个子项目单独补充 UI 约束
- 在确实无法避免时，局部使用 `!important`

禁止：

- 直接全局覆写 `el-button`、`el-tabs`、`el-radio-button`
- 依赖 Element 内部 DOM 顺序做脆弱补丁
- 把单页视觉补丁写成全项目规则
- 用大量 `!important` 掩盖结构问题

## 7. 第七法则：移动端与响应式

- 断点优先按 Element Plus 断点体系处理
- 移动端侧栏优先改为 `el-drawer`
- 响应式栅格优先用 `:xs/:sm/:md/:lg/:xl`
- 不为简单布局场景手写一套重复 `@media`

## 8. 第八法则：子项目专属约束下沉到子项目文档

全项目规则只定义通用法则。

如果某个子项目需要：

- 自己的视觉语言
- 自己的 token 体系
- 对 Element 的局部深度接管

这些内容应写进该子项目自己的 UI 文档，而不是继续堆在全局规则里。
