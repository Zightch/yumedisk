# compact 语料与测量数据

这里只提交清单哈希和测量 TSV；切片 bin、VHD 和个人文件字节不进 git。
切片和 `manifest.jsonl` 在 `vm_win11` 的 `C:\corpus\slices\`，磁盘保持挂载，不要删除。

## 当前清单

| 文件系统 | 窗口数 | 原始字节 | `manifest.jsonl` SHA-256 |
| --- | ---: | ---: | --- |
| FAT32 | 877 | 28 078 080 | `245fda7822d0b669feca3ea448e52f1d9069895b6fffeba7efc1d6ca6f5c00a6` |
| exFAT | 858 | 27 627 520 | `853aa6b5e69d1a564474a45f40cca87e09c3aa82af64489f76210234a52ba5e3` |

两侧都是 4 KiB 簇，窗口 4096 / 32768 / 61440 字节。

## TSV 来源

| 文件 | 侧 | 测量工具 | 生成时间 |
| --- | --- | --- | --- |
| `go-fat32-20261108c.tsv` | Go | `corpus-measure` @ `e6823bd` | 2026-11-08 |
| `go-exfat-20261108c.tsv` | Go | `corpus-measure` @ `e6823bd` | 2026-11-08 |
| `rust-fat32-20261108.tsv` | Rust | `corpus-measure`（批量计时） | 2026-11-08 |
| `rust-exfat-20261108.tsv` | Rust | `corpus-measure`（批量计时） | 2026-11-08 |

19 列：`impl fs region class size id payload_class balanced_code balanced_wire
network_code network_wire zstd1 zstd3 zstd_high flate4k flate8k zstd1_ns zstd3_ns
zstd_high_ns`。`*_ns` 是每窗口每码的单次编码耗时，按批摊薄后取三轮最低值。

本次重跑后仍有 0 计时：Go FAT32 1/877（`zstd1_ns`），Go exFAT 1/858（`zstd1_ns`），
Rust 两盘均 0。带 0 的行由 `policy-replay` 的 `isComplete` 排除，不进 `T`。

## 重跑

在 `vm_win11` 上：

```powershell
C:\corpus\corpus-measure-go.exe -dir C:\corpus\slices\fat32 -out C:\corpus\slices\go-fat32.tsv
C:\corpus\corpus-measure-go.exe -dir C:\corpus\slices\exfat -out C:\corpus\slices\go-exfat.tsv
C:\corpus\corpus-measure-rust.exe -dir C:\corpus\slices\fat32 -out C:\corpus\slices\rust-fat32.tsv
C:\corpus\corpus-measure-rust.exe -dir C:\corpus\slices\exfat -out C:\corpus\slices\rust-exfat.tsv
```

回放（主机）：

```bash
cd compact/go
go run ./cmd/policy-replay \
  -tsv ../../compact/corpus/go-fat32-20261108c.tsv,../../compact/corpus/go-exfat-20261108c.tsv,../../compact/corpus/rust-fat32-20261108.tsv,../../compact/corpus/rust-exfat-20261108.tsv \
  -holdout 0.5 -decode-ns 1 -out report.tsv
```

同一清单、同一策略、同一编码器的 wire 字节两次回放一致（已验证）。
