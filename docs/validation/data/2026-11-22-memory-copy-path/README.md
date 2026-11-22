# 2026-11-22 内存介质普通读写路径原始数据

对应报告：[`../../memory-media-copy-path-2026-11-22.md`](../../memory-media-copy-path-2026-11-22.md)。

文件：

- `rounds-protomem.csv`：`ProtogeneticMemoryMedia`（只有 `read_locked` / `write_locked`）
  的 8 个用例 × 5 轮明细。
- `rounds-dense.csv`：`DenseMemoryMedia`（页直接交付）的 8 个用例 × 5 轮明细。
- `summary-protomem.csv`、`summary-dense.csv`：按用例取中位数的汇总。
- `timing-summary.csv`：AppKernel/BackendRust 计时采样的每笔平均值和累计值。

字段：

- 吞吐：`read_mbps`、`read_iops`、`write_mbps`、`write_iops`
- CPU：`cpu_total_s`、`cpu_user_s`、`cpu_kernel_s`、
  `avg_user_machine_pct`、`avg_kernel_machine_pct`、
  `peak_user_one_core_pct`、`peak_kernel_one_core_pct`
- 内存：`ws_peak_mb`、`private_peak_mb`、`ws_end_mb`
- 运行：`wall_s`、`exit_code`

测试参数见报告第 1 节；复现脚本为
[`../../../../windows/rust-cli/scripts/bench-memory.ps1`](../../../../windows/rust-cli/scripts/bench-memory.ps1)。
