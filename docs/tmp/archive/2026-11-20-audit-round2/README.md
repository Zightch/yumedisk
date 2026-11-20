# 第二轮原则审计整改（2026-11-20）

状态：已完成。本轮修复 `f69fe25..HEAD` 新代码的并发、状态、边界问题，并整理全量文档的层级归属。

代码提交：

- `e876630` W1 KMDF：异步 slot 单一完成者，关闭预算覆盖 detach。
- `560ff5f` W2 SCSI：target 实例号、直写排水计数、EjectPending 时序。
- `7200051` W3 host-media：释放只 flush 一次，拆组件，删导入 shim。
- `c4690d0` W4 server：删 payload 回退与二次校验，sessionstatus 下沉。
- `68b632c` W5 sessionio：lane 子包，测试按职责拆分。
- `c12b448` W6 cache：live_count 唯一，materialize helper，worker/helpers.rs。
- `98f761d` W7 mkfs/imgfmt：分区下限校验，MFT bitmap 单一构造，文件去前缀。
- `5e98e0c` W8：StopPending attempt 用 `Flags`/`Reserved` 透传。
- `7035e26` W9：BackendRust 统一 `settle_stop_pending`，宿主三态映射。
- `daadcbd` W10：删除 `AkDetachDisk`。
- `2457049` W11：探针覆盖 target 复用与延迟 ack。
- `76ce342` W13、`27cede3` W14、`619f39e` W15、`c467fb8` W16：组件、核心层、项目/验证、tmp/进度文档整理。

验证：W12 的 16 条构建与测试命令全部退出码 0；server、cache、compact、network-core、BackendRust、host-media、rust-cli、tauri、两个驱动、两个探针和 AppKernel 均通过；主文档本地链接检查 0 断链。

已确定约束：`mkfs --new 64` 继续成功；NTFS 下限按分区 `64 MiB - 1 MiB` 元数据预留检查，实际卷约 63.96 MiB。

本轮未执行：VM 实机回归（W1–W11 的驱动/宿主行为由构建门、单元测试和探针构建覆盖）。
