# 组件地图

本文只回答三件事：

- 组件在哪
- 组件管什么
- 详细语义去哪看

## 总体结构

当前缓存层不是独立宿主，而是 `host-media` 中 `NetworkMedia` 内部的一个子系统：

```text
BackendRust
   <-> NetworkMedia
        ├─ 路径选择 -> DiskSession
        └─ cache
             ├─ touched
             ├─ orchestration
             ├─ cache state
             ├─ resident
             ├─ pre_write
             ├─ temp
             ├─ execution / heavy_io_gate
             └─ worker runtime
```

`BackendRust` 继续保留字节语义，`DiskSession` 继续保留远端 I/O 语义，`cache` 负责把两边接起来。

## 组件索引

| 文档 | 代码入口 | 主要职责 |
| --- | --- | --- |
| [touched.md](./touched.md) | `cache/src/touched/mod.rs` | 把任意字节请求映射成按块对齐的 touched block 列表 |
| [resident.md](./resident.md) | `cache/src/resident/` | 承载 `2Q`、resident block、dirty ranges、pending patches |
| [pre_write.md](./pre_write.md) | `cache/src/pre_write/` | 承接 `resident miss + authoritative temp miss` 的冷写块 |
| [temp.md](./temp.md) | `cache/src/temp/` + `cache/src/cache/state/temp_catalog.rs` | 承接 snapshot / spill / flush，以及 `spilled_dirty` 命中语义 |
| [state.md](./state.md) | `cache/src/cache/state/` | 聚合 resident、pre_write、temp catalog、waiters 和 action 类型 |
| [orchestration.md](./orchestration.md) | `cache/src/cache/orchestration/planning.rs` `foreground.rs` `transitions.rs` | 负责前台裁决、排队、等待、重判和 completion 提交 |
| [execution.md](./execution.md) | `cache/src/cache/execution.rs` `cache/src/cache/heavy_io_gate.rs` | 承接 temp/right 同步重 I/O 执行和预算门控 |
| [worker.md](./worker.md) | `cache/src/cache/orchestration/jobs.rs` `cache/src/cache/orchestration/worker/` | 承接后台调度、exec/send 队列和 worker 角色分工 |

## 阅读顺序

建议按下面顺序阅读文档：

1. [README.md](./README.md)
2. [usage-model.md](./usage-model.md)
3. [touched.md](./touched.md)
4. [orchestration.md](./orchestration.md) 和 [state.md](./state.md)
5. [resident.md](./resident.md)、[pre_write.md](./pre_write.md)、[temp.md](./temp.md)
6. [execution.md](./execution.md) 和 [worker.md](./worker.md)
7. [runtime-constraints.md](./runtime-constraints.md)
8. [perf.md](./perf.md)

## 目录职责范围

这版文档把原先跨组件的“行为模型 / 阻塞模型”总述页拆回组件自身。

现在的固定约定是：

- touched 只讲块映射，不讲热点、dirty、temp
- resident 只讲 `2Q`、load、dirty、pending patch 和 admission
- `pre_write` 只讲冷写聚合、物化、drain 和自身四链
- temp 只讲 backend、catalog、lifecycle、reader / install / send / delete 语义
- state 只讲状态聚合和协调谓词
- orchestration 只讲裁决、排队、等待、重判和 transition 提交
- execution 只讲同步重 I/O 的统一执行入口
- worker 只讲调度、队列和后台执行角色

后续如果代码继续演进，也应该优先往这些固定归属里补，而不是再长出新的总述页。
