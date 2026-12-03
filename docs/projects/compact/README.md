# Compact

`compact/` 是数据面压缩子项目，包含 wire format、Rust 与 Go 两套编解码、选择策略和
点对点基准座子。`network-core` 与 `server` 已接入版本 `1` / `2` / `3` 的编解码。

## 当前范围

- 压缩码：raw、zstd-1、zstd-3、zstd-high、delta-u32、shuffle16、solid-byte；
  chunked-flate 的实现已从 Go/Rust codec 和基准座子删除，wire code `4` 保留未使用，
  所有版本的解码器都拒绝它；
- 版本：`0` raw/solid；`1` 按长度试 zstd；`2` cache 关的冻结静态表；`3` cache 开
  的静态表套件；
- 客户端按 cache 档广告版本集：cache 关 `{0,1,2}`，cache 开 `{0,1,2,3}`；
  服务端能力集是 `{0,1,2,3}`，不感知缓存档；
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
- v2/v3 协商号必须保留：旧端点仍会宣告 `2` / `3`，删除协商号属于协议升级，不在本轮范围；本轮只收敛发送策略，不删除版本号；
- `network-core` 和 `server` 各自依赖同语言的实现，共用同一份格式和测试向量；
- 阈值调整先跑基线，再改两侧策略，最后用 `--baseline` 检查回退。
