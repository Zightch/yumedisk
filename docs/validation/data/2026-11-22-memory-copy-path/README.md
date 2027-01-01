# 2026-11-22 内存介质普通读写路径原始数据

> 历史数据说明：本文记录当时构建的测量结果与结论，正文中的 `Media::read_locked` / `write_locked`、`DiskSessionAtIo`、`AtIo` 等是当时接口或内部名称；当前公共接口为 `ByteIo` 的 `read_at`、`write_at`、`fill_range`、`flush`（见 [ByteIO SDK 与绑定](../../../public/byteio-sdk.md)），本文正文保持当时记录，未按新名称回写或重新测量。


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

测试参数见报告第 1 节。复现脚本 `bench-memory.ps1` 和 `ProtogeneticMemoryMedia`
已在 2026-11-23 收口时移除；原始 CSV 保留为历史记录。
