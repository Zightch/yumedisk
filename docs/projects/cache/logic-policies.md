# 逻辑策略

## temp 根目录

单盘 temp 根目录建议为：

`<system temp>/yumedisk-cache/<cache_id>/`

## 当前固定约束

- 同一块同一时刻只允许一个 resident-temp flush snapshot
- `temp_slots` 同时约束 temp live 数和 temp in-flight 数
- 如果下游 I/O 出现 terminal error，缓存层按上层失效处理逻辑收口
