# tauri-client 结构与开发约定

本文记录 `windows/tauri-client` 的目录组织、命名、分层和前后端职责约定。视觉与 Element Plus 规则见 [UI 规范](./ui-guidelines.md)，页面设计见 [UI 设计](./ui-design.md)，Tauri 命令表见 [Tauri 命令接口](./commands.md)。

## 目标

- 使用 `Tauri + Vue 3 + TypeScript`，按前端标准结构组织，不沿用 Qt/C++ 按类拆目录的做法。
- 先保证最小可运行路径，先明确用户要完成的动作，再补页面表现、动画、主题和更多宿主能力。
- UI、流程编排、宿主桥接保持分层清晰，不引入额外复杂度。

## 目录组织

- `src/app`：应用入口、App 壳、全局 provider、主题装配、全局初始化。
- `src/pages`：页面级视图，只负责页面结构与页面级编排。
- `src/widgets`：页面内可复用的大块 UI 区域，例如列表区、顶部栏、设置面板。
- `src/features`：面向单个用户动作的最小功能模块，例如创建盘、删除盘、恢复盘、切换主题。
- `src/entities`：领域对象、类型、映射、展示模型，不放页面逻辑。
- `src/shared`：通用 UI 组件、工具、样式、常量、基础 API 封装。
- `src-tauri/src`：宿主桥接层，只负责 Tauri command、权限、原生能力接入，不堆 UI 编排逻辑。
- `src-tauri/src/commands`：按能力拆分 Tauri command，只做参数/DTO 转换并调用领域入口。
- `src-tauri/src/disk`：统一磁盘目录服务，持有 runtime 修改、持久化与失败回滚、live compact 重协商、syncing 收尾、状态对账和自动挂载。
- `src-tauri/src/network`：网络会话入口、共享 handover 原语、草稿流、恢复 worker、挂载/弹出/删除会话流程和网络事件 reconcile。
- `windows/host-runtime/src`：与 CLI 共用 `SessionSlot`、Compact 档位协商、单实例管道、URI 解析与 entry 获取。
- `src-tauri/src/protocol`：向浏览器导入、诊断和网络重试分发已解析的动作。`single_instance.rs` 负责窗口唤醒。
- `src-tauri/src/browser_import_preview`：浏览器导入预览队列与 prepare/confirm/dismiss。
- `src-tauri/src/state`：Rust 侧运行态持有、服务装配；`ClientState.img_host` 持有共享 `img_host` 格式注册表，启动时从可执行文件同目录加载插件。
- `src-tauri/src/backend`：应用会话与配置持久化。`backend/media.rs` 负责介质构造、文件探测和错误映射，文件盘通过 `img_host` 接入插件。
- `src-tauri/src/pending_file.rs`：在目标目录排他创建临时文件。配置写完并执行 `sync_all` 后替换原文件；新 RAW 文件只允许发布到不存在的路径。

## 命名规范

- Vue 组件文件使用 `UpperCamelCase`，例如 `DiskCard.vue`、`CreateDiskDialog.vue`。
- 组件主目录可使用 `UpperCamelCase`，例如 `DiskCard/`。
- 组合式函数使用 `useXxx.ts`，例如 `useTheme.ts`、`useCreateDisk.ts`。
- 普通模块、工具、服务、适配器、映射器文件使用 `lowerCamelCase`，例如 `backendClient.ts`、`diskMapper.ts`。
- 非组件目录、功能目录、领域目录使用 `lowerCamelCase`，例如 `features/createDisk`、`shared/styles`。
- TypeScript 类型、接口、枚举、类使用 `UpperCamelCase`。
- 变量、函数、参数、props、emits、store 字段使用 `lowerCamelCase`。
- 常量仅在“跨模块共享且长期不变”时使用 `UPPER_SNAKE_CASE`。
- CSS class 名使用语义化 `kebab-case`。

## 分层与依赖

- 不按“技术类型”堆平文件；按职责和最小可运行路径拆分。
- 页面层依赖 `widgets` / `features` / `entities` / `shared`，不要反向依赖。
- `features` 可以组合 `entities` 和 `shared`，但不要直接耦合页面实现细节。
- `entities` 只放领域模型、类型和映射，不放页面交互逻辑。
- `shared` 只放跨模块通用的内容，不放业务代码。
- `src-tauri` 与 `src` 之间通过桥接接口交互，不把 Rust 内部结构直接泄露到前端组件树。

## 状态与职责

- UI 不持有第二份业务状态；运行状态集中在宿主状态或前端业务状态容器中，组件只持有展示态与交互态。
- 前端组件不直接消费底层 backend 原始结构，先经过面向 UI 的模型映射。
- `src-tauri` 保持薄桥接定位：command 只做参数/DTO 转换并调用 `disk` / `network` 领域入口；状态修改、持久化、回滚、对账和自动挂载由领域服务唯一持有。
- 状态分类、唯一持有者和前端不复制状态的详细规则见 [UI 设计第 12 节](./ui-design.md#12-状态模型)。
- 前端共享错误解析集中在 `shared/errors`；`features/homeBootstrap` 拆成会话启动、主页磁盘目录和主题组合式函数，组合层只做装配。

## Vue / TypeScript 约定

- 优先使用 Composition API。
- Vue 单文件组件优先使用 `<script setup lang="ts">`。
- props、emits、返回值类型尽量显式声明。
- 优先使用父子通信、组合式函数和 feature 内状态，不引入隐式事件总线。
- 先做最小可用实现，不为未来假设过度抽象。
- 一个文件同时承担多种职责时，拆成 feature、widget、entity 或 shared 内的更小组件。

## 样式约定

- 全局主题变量、`src/shared/styles` 共享样式、Element Plus 接管和局部样式边界按 [UI 规范](./ui-guidelines.md)。
- 不在组件内散落硬编码颜色和尺寸；组件局部样式只处理局部结构差异，不重复定义主题规则。
- 动画、主题和交互反馈先统一机制，再做局部特效。

## Tauri / Rust 侧约定

- `src-tauri` 代码按能力模块拆分，不写成单个巨型 `lib.rs`。
- Tauri command 名称、参数、返回结构保持清晰并尽量稳定；命令层不持有流程顺序、持久化或回滚逻辑。
- 磁盘目录的读写前对账统一走 `disk` 的 reconcile 入口；自动挂载决策和执行只由后端实现一次。
- 网络盘草稿、导入确认、恢复和挂载共享 `network/handover.rs` 的会话准备、唯一性校验和提交/丢弃原语。
- Rust 侧优先返回清晰的 DTO，不把前端绑死在内部实现细节上。
- 只有确实涉及权限、性能、原生能力或 FFI 时，才把逻辑下沉到 Rust。

## 变更原则

- 优先重建清晰结构，不在混乱结构上继续平铺逻辑。
- 新增代码先判断属于 page、widget、feature、entity 还是 shared，再决定落点。
- 一个目录同时承担多种职责时，主动按职责拆分。
