# compact 语料与测量数据

这里只提交清单哈希和测量 TSV；切片 bin、VHD 和个人文件字节不进 git。
切片和 `manifest.jsonl` 在 `vm_win11` 的 `C:\corpus\slices\`，磁盘保持挂载，不要删除。

## 当前清单

| 文件系统 | 窗口数 | 原始字节 | `manifest.jsonl` SHA-256 |
| --- | ---: | ---: | --- |
| FAT32 | 877 | 28 078 080 | `245fda7822d0b669feca3ea448e52f1d9069895b6fffeba7efc1d6ca6f5c00a6` |
| exFAT | 858 | 27 627 520 | `853aa6b5e69d1a564474a45f40cca87e09c3aa82af64489f76210234a52ba5e3` |
| NTFS（Win11 C:） | 1 829 | 59 244 544 | `502c8ed3bc739c4aba9e266484f9a5ba6ea124aa550e094b5b0d81376830cf38` |

FAT32 / exFAT 是 4 KiB 簇，窗口 4096 / 32768 / 61440 字节。

NTFS 语料从 `vm_win11` 的 `C:\corpus\win11-src` 抽取（`cmd/corpus/extract -limit 4`），
覆盖 NTFS `$MFT`、`$LogFile`、`$Bitmap`、目录索引，以及 DLL/EXE/SYS、字体、JPEG、
PCM/WAV、CAB、文本和大型文件。抽取走管理员通道读原始卷，只读。

## TSV 来源

| 文件 | 侧 | 测量工具 | 生成时间 |
| --- | --- | --- | --- |
| `go-fat32-20261108c.tsv` | Go | `corpus-measure` @ `e6823bd` | 2026-11-08 |
| `go-exfat-20261108c.tsv` | Go | `corpus-measure` @ `e6823bd` | 2026-11-08 |
| `go-win11-20261108.tsv` | Go | `corpus-measure` @ `e6823bd` | 2026-11-08 |
| `rust-fat32-20261108.tsv` | Rust | `corpus-measure`（批量计时） | 2026-11-08 |
| `rust-exfat-20261108.tsv` | Rust | `corpus-measure`（批量计时） | 2026-11-08 |
| `rust-win11-20261108.tsv` | Rust | `corpus-measure`（批量计时） | 2026-11-08 |

20 列：`impl fs region class size id payload_class balanced_code balanced_wire
network_code network_wire zstd1 zstd3 zstd_high flate4k flate8k zstd1_ns zstd3_ns
zstd_high_ns feature`。`*_ns` 是每窗口每码的单次编码耗时，按批摊薄后取三轮最低值；
`feature` 是 `table` / `audio` / `repeat` / `dense` 特征档。

`payload_class` 和 `feature` 已用当前的 `Classify` / `FeatureClassOf` 重新生成
（`cmd/corpus/reclass`），编码长度和计时列不变。如果分类或特征规则再次变化，优先用
`cmd/corpus/reclass` 重算这两列，而不是重跑整份测量。

0 计时：Go FAT32 1/877、Go exFAT 1/858、Go NTFS 3/1829，都是 `zstd1_ns`；
Rust 三份都是 0。带 0 的行由 `policy-replay` 的 `isComplete` 排除，不进 `T`。

## 重跑

工具源码在 `compact/go/cmd/corpus/{extract,measure,reclass,transform}`。在
`compact/go` 下可以直接运行，也可以先构建成 exe：

```powershell
cd compact\go
go run ./cmd/corpus/measure -dir C:\corpus\slices\fat32 -out C:\corpus\slices\go-fat32.tsv
go run ./cmd/corpus/extract -volume C -fs ntfs -root C:\corpus\win11-src -out C:\corpus\slices\win11 -limit 4
go run ./cmd/corpus/reclass -dir C:\corpus\slices\fat32 -tsv C:\corpus\slices\go-fat32.tsv
go run ./cmd/corpus/transform -dir C:\corpus\slices\fat32 -out C:\corpus\slices\transform.tsv
```

在 `vm_win11` 上重跑测量：

```powershell
C:\corpus\corpus-measure-go.exe -dir C:\corpus\slices\fat32 -out C:\corpus\slices\go-fat32.tsv
C:\corpus\corpus-measure-go.exe -dir C:\corpus\slices\exfat -out C:\corpus\slices\go-exfat.tsv
C:\corpus\corpus-measure-go.exe -dir C:\corpus\slices\win11 -out C:\corpus\slices\go-win11.tsv
C:\corpus\corpus-measure-rust.exe -dir C:\corpus\slices\fat32 -out C:\corpus\slices\rust-fat32.tsv
C:\corpus\corpus-measure-rust.exe -dir C:\corpus\slices\exfat -out C:\corpus\slices\rust-exfat.tsv
C:\corpus\corpus-measure-rust.exe -dir C:\corpus\slices\win11 -out C:\corpus\slices\rust-win11.tsv
```

NTFS 语料重新抽取（管理员）：

```powershell
C:\corpus\corpus-extract.exe -volume C -fs ntfs -root C:\corpus\win11-src -out C:\corpus\slices\win11 -limit 4
```

回放（主机）：

```bash
cd compact/go
go run ./cmd/policy-replay \
  -tsv ../../compact/corpus/go-fat32-20261108c.tsv,../../compact/corpus/go-exfat-20261108c.tsv,../../compact/corpus/go-win11-20261108.tsv,../../compact/corpus/rust-fat32-20261108.tsv,../../compact/corpus/rust-exfat-20261108.tsv,../../compact/corpus/rust-win11-20261108.tsv \
  -holdout 0.5 -decode-ns 1 -out report.tsv
```

同一清单、同一策略、同一编码器的 wire 字节两次回放一致（已验证）。
