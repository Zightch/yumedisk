# 前台读写编排

`cache/src/cache/mod.rs` 提供正式接口和运行时构造。`read/`、`write.rs` 按请求类型编排，`wait.rs` 维护前台等待。读写共用 [touched](./touched.md) 字节范围映射，状态判断与交接在同一把主锁下完成。

## 读取

1. `read/mod.rs` 判断 large read 旁路。达到阈值、范围与 flush 不重叠且相关 resident 块都不脏、不在加载时，直接在调用线程读后端。
2. `read/span.rs` 在至少两个块同时缺失、没有加载中块时，一次读取首末缺失块之间的跨度。读取期间 Flush 按范围记录提交/确认/退回；返回后按最新状态决定 copy、overlay、机会性安装，只把与这些变更范围重叠的缺失块交给逐块重判。跨度读不推进预取。
3. 逐块读取命中 Ready 时复制并记录命中；加载中等待 `RemoteLoad`。flush 覆盖块提交 `ReadJob::Flush`：锁内复制覆盖范围，锁外合并首末缺口做一次读，只回填缺口，不装入 resident。
4. 其余缺失块调用 `reserve_load`。若 FIFO 头正在加载则等 `ResidentAdmission`；若为脏块则先交接到 flush，再重新选择。预留成功后才推进预取并提交 `ReadJob::Remote`。线程等回复时不持有主锁。

## 写入

1. large write 达阈值且不覆盖任何 resident 块时，将本次字节直接交给 flush，使用 `Immediate`。若等待期间有块装入，则回到逐块路径。
2. 逐块 Ready 命中时直接 patch 并记录命中，加载中等待。缺失时不读后端：整块覆盖用 `Immediate`，局部写用 `Hold`。
3. 前台写和脏块淘汰共用 `finish_submission`。提交结果由 `FlushState::try_submit` 决定：成功通知 scheduler；inflight 重叠等待确认或退回；容量不足时登记压力、通知 scheduler、等待容量变化，醒来撤销登记。
4. 每次等待都释放主锁，醒来后按当前 resident 和 flush 状态从头裁决，不沿用旧快照。后台扫描共用准入规则但不阻塞等待。

[运行状态](./state.md) 说明远端读结果的有效性；[worker](./worker.md) 说明队列、派发和停止；[使用模型](./usage-model.md) 说明宿主边界。
