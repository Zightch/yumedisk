# Compact

`compact/` 是数据面压缩子项目，包含 wire format、Rust 与 Go 两套编解码、选择策略和
点对点基准座子。生产侧尚未接入。

## 当前范围

- 压缩码：raw、zstd-1、zstd-3、zstd-high、chunked-flate、solid-byte；
- 策略：`cpu` / `balanced` / `network` 三档，按载荷类别和长度选择；
- 座子：语料矩阵、链路时间模型、策略与 oracle 对比、固定场景回放；
- 一致性：Rust 和 Go 共用 `compact/vectors/v1/`，双向解码由两侧测试覆盖。

## 入口

- [子项目说明](../../../compact/README.md)
- [wire format](../../../compact/docs/wire-format.md)
- [选择策略](../../../compact/docs/policy.md)
- [基准座子](../../../compact/docs/benchmark.md)
- [接入方式](../../../compact/docs/integration.md)

## 固定约定

- codec 只处理内存字节，不读配置、不建连接、不写日志；
- 策略只决定压缩码，收益回退由 codec 包装函数执行；
- 新压缩码必须先让收发双方具备解码能力，再开始发送；
- `network-core` 和 `server` 各自依赖同语言的实现，共用同一份格式和测试向量；
- 阈值调整先跑基线，再改两侧策略，最后用 `--baseline` 检查回退。
