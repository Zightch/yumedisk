# compact 策略 TODO

本 TODO 是 compact 这一轮的执行文档。2026-11-06 的草案收进这里，之后以本文件为准。范围只在 `compact/`：做成不依赖操作系统的压缩组件，用固定记分板决定策略留不留。线上 `server/internal/proto/compression.go` 和客户端里按长度试 zstd 的路径，在本 TODO 的替换条件满足之前不动。

## 目标要求

compact 是一个和 cache 同类的纯组件。它不做磁盘、不做套接字、不自己测带宽。

发送端按盘持有一份历史。一次调用的输入是原始字节、载荷起始偏移、这张盘的历史，以及调用方传入的开销档。开销档可以空着，表示这一行策略不考虑链路。输出是压缩码和 body。接收端只按压缩码解码，不读发送端的历史。Rust 用 libzstd，Go 用 klauspost，两侧可以选出不同的码。同一侧上，同一段历史必须得到同一个码。

线格式保持现有定义：`0` raw、`1` zstd-1、`2` zstd-3、`3` zstd-high（level 10）、`4` chunked-flate、`255` solid-byte。两侧 compact 都能解码这些码。默认发送只用 `0`、`1`、`2`、`255`。某一行策略在记分板上赢得它事先声明的格子之后，那一侧才可以开始发 `3` 或 `4`。

收益线不变：省下的字节不少于 `max(64, 原始长度的 5%)`，body 不超过 60 KiB。空载荷发 raw，全同字节发 solid-byte。

效率的主数是整条 trace 的服务时间 `T`，定义在「实现细节」。策略算法不封口。新算法只要走同一个 `send` 接口，就用同一张记分板决定留不留。`by-len` 是基线。还没有行在声明的格子上赢过 `by-len` 时，默认策略就是 `by-len`。

模块在声明格子上稳定赢过 `by-len`、保护格子不退，并且双方都将使用 compact 解码之后，按 [`compact/docs/integration.md`](../../compact/docs/integration.md) 替换线上编码和解码。

## 当前现状

线上规则是：空载荷 raw，全同字节 solid-byte，短于 1 KiB raw，1–4 KiB 试 zstd-1，更长试 zstd-3，不过收益线就 raw。它没有分类器，也没有区域记忆。

`compact` 里的 `select` 仍是无状态分档。等距最多抽 4096 字节，种类不少于 200 且几乎没有零字节就判 incompressible 并发 raw。balanced 档对 sparse 会选 zstd-high。这套分档还不是记分板的基线。

`RegionPolicy` 已写在 `compact/rust/src/policy/region.rs` 和 `compact/go/policy_region.go`。它只把 incompressible 且至少 1 KiB 的窗口改成试一次 zstd-1，失败则按 1 MiB 区域跳过 1、2、4… 次，上限 128；像分配表的失败不退避。它还没有接到座子回放，也还没有 `send` / `recv`。

合成座子仍是 10 类 × 8 个长度。那 80 条由分类规则的同一套设想生成，只留作单元夹具。验收用真实窗口。

虚拟机 `C:\corpus` 上有两块仍挂着的 512 MB 动态 VHD，4 KiB 簇：FAT32 是 R:，exFAT 是 S:。切片在 `C:\corpus\slices`，窗口长度 4096、32768、61440。主机副本在 `tmp/compress-corpus/kept-20261106/`，含 19 列 TSV 和 `regret.txt`。个人文件字节、VHD、切片 bin 不进 git。旧 NTFS 比率在 `tmp/compress-corpus/` 的 16 列 TSV 里，镜像已删，没有编码时间。

已经量到的 FAT32 wire/raw：

| 窗口 | 实现 | zstd-1 | zstd-3 | level 10 | flate 4 KiB | flate 8 KiB | 当前 balanced |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 4 KiB FAT 链 | Go | 1.003 | 1.003 | 0.503 | 0.503 | 0.503 | 1.000 |
| 4 KiB FAT 链 | Rust | 0.503 | 0.503 | 0.503 | 0.356 | 0.356 | 0.503 |
| 32 KiB FAT 链 | Go | 1.000 | 1.000 | 0.578 | 0.505 | 0.529 | 1.000 |
| 32 KiB FAT 链 | Rust | 0.577 | 0.578 | 0.578 | 0.355 | 0.350 | 0.578 |
| 32 KiB 文本 | 两侧 | 0.036 | 0.037–0.038 | 0.032–0.037 | 0.099–0.100 | 0.081 | 0.037–0.038 |
| 32 KiB BMP | 两侧 | 0.105 | 0.105 | 0.105 | 0.191–0.194 | 0.135–0.136 | 1.000 |
| JPEG | 两侧 | 约 0.97 | 约 0.97 | 约 0.97 | 约 0.97 | 约 0.97 | 约 0.98 |

32 KiB BMP 被标成 incompressible，balanced 比率 1.000。按长度试 zstd 的生产规则在这批窗口上已经是 0.108 左右。MFT、目录、位图、`$LogFile` 两侧 level 1 就过收益线，旧 NTFS 大约 0.03–0.14。Go 上 TTF 的 zstd-1 往往不如 zstd-3（32 KiB：0.667 对 0.579）。JPEG 和 64 MB 随机文件维持 raw。新格式化卷的空闲簇是 solid-byte；用过的卷上，空闲簇里可以是残留数据。

文件字节的后悔值用这份混合，避免 JPEG 窗口数把平均拉偏：JPEG 35%、DLL 15%、PCM 10%、随机大文件 10%、空闲 10%、元数据 5%、TTF 5%、文本 5%、BMP 5%。相对只含 raw、solid-byte、zstd-1、zstd-3 的 oracle，Go 的 balanced 多发 3.9%，按长度试 zstd 多发 0.1%；Rust 分别是 4.1% 和 0.1%。Go 的 4 KiB FAT 链 8 个窗口全是 raw，level 1 和 3 过不了线，level 10 能少发其中 16270 字节。

zstd 时间是 1 次预热后 5 次的中位数。Rust 的 zstd-1 在 4 KiB 上大约 5–20 µs。Go 的 level 10 在 4 KiB FAT 链上大约 0.86 ms，60 KiB 上大约 8.6 ms。Go 汇总里的 0.0 µs 是没量到，不是免费。分块 flate 只有 body 长度，没有编码时间。exFAT 这张镜像的 FAT 几乎是空的。没有有空洞的 FAT，没有视频，没有已经压过的音频，没有留存的 NTFS 镜像，也没有按真实请求顺序排的 trace。

## 工作内容

工作按下面的顺序走。每一行策略上场前写明要赢的格子和不许退的格子。默认不许退的是两条账本在 lan 上的 depth 1 和 depth 8，`T / T_by-len` 不超过 1.02。要赢的格子必须 `T / T_by-len` 低于 1，并且说得出是 wire 少了还是少调用了编码器。一次只改一个算法或一个参数。Go 和 Rust 分开留胜者。

1. 把记分板做成 compact 的回放，先跑通 raw、`by-len`、oracle 三列，冻住 trace 清单的哈希。trace 第一版用现有切片：同一区域按窗口序号排，区域之间用不同的 1 MiB 起始偏移隔开。策略从这一步起走 `send(offset, bytes)` / `recv(code, body, length)`，`send` 只编码一次。
   - 若 Go 的 zstd 时间大量是 0，或同一条 trace 重跑的 wire 字节不一致：停在这一步，先换得量得到亚微秒的计时，并修到 wire 可重复。记分板的 `T` 在这之前不能用来接受或拒绝策略。
   - 若 flate 仍没有编码时间：`by-len` 和 `probe` 可以上场，`flate-max` 以及任何会发码 `4` 的行不能上场。
2. 把 `probe` 放上记分板。它在 `by-len` 上增加一次 zstd-1 试探和区域退避，像分配表的失败不退避。这一行要赢的格子是文件账本在 depth 8 上的 `T`：顺序 JPEG 和随机文件少做编码，wire 相对 `by-len` 不增加。BMP 的 wire 洞相对的是现在的 `select`，不是 `by-len`；`by-len` 对 4 KiB 以上已经会试 zstd-3。
   - 若 depth 1 的 `T` 几乎不动，depth 8 下降且 wire 不增加：这一行在吞吐格子上赢，留下。depth 1 不动是因为 RTT 占满单请求时间，不据此否定这一行。
   - 若文件账本的 wire 变大：退避跳过了还能压的窗口。下一步把退避上限调小，或提高进入退避所需的连续失败次数，只改这一个参数再跑。调完仍变大，这一行不留，问题记在「哪些窗口被跳过」上。
   - 若 Go 的 FAT 链 wire 仍是 1.0，而 oracle 用 level 10 或 flate 能到大约 0.50：退避参数解决不了这个格子。下一步不是继续调退避，而是做第 3 步。
   - 若表检测把 JPEG 或随机窗口当成分配表，使这些窗口一直在试压缩：收紧表检测的样本数或众数比例，只改这一个参数。收紧后若密集 FAT 链不再被当成表，把参数退回，改走第 3 步用更强的码，而不是把 FAT 放进退避。
3. 加一行 `table-strong`，只在像分配表的窗口上试本侧更强的码，其他窗口仍走当时的胜者。Go 的候选是 level 10 和 flate 9，Rust 的候选是 flate 9，因为 Rust 的 FAT 链上 flate 大约 0.35，zstd 大约 0.50。这一行要赢的格子是元数据账本在 mobile 和 poor 上的 `T`。
   - 这一步的前提是 flate 编码时间已经量到。若没量到，先补时间，不猜谁更快。
   - 若某个更强码的 wire 更好，但 lan 的保护格子退过 1.02：这个码不进默认发送。它只留在第 5 步的链路档里。下一步把该码的级别降一档再跑一行，例如 flate 9 降到 6，或暂时不发 level 10。降一档后 wire 优势消失，就放弃这个码。
   - 若 Go 上 level 10 和 flate 的 `T` 差在容差内：留下编码时间更短的那个，另一个不再作为 FAT 的默认候选。
   - 若 Rust 上 zstd-1 的 `T` 已经不低于 flate：Rust 的 `table-strong` 不发码 `4`，FAT 链继续用 zstd-1。
4. 把 `flate-max` 放上记分板：准入和当时的胜者相同，贵的那一档对所有非 solid 窗口都改成 8 KiB 分块、flate 9。要赢的格子同样是元数据账本的 mobile 和 poor。
   - 若文本或 BMP 的 wire 变差，并且 poor 的 `T` 也变差：放弃「所有窗口都用 flate」。不靠降级把这一行救成全局默认。FAT 上的收益留在第 3 步。
   - 若 wire 更好但 lan 退过 1.02：只把 flate 级别降到 6，再跑一行。
   - 若 4 KiB 分块和 8 KiB 分块的 `T` 差在容差内：留下 8 KiB，不再扫块大小。
5. 做 `link` 的条件是：已经有两行策略分别在不同链路上赢，例如一行在 lan 赢、另一行在 poor 赢，不能同时当默认。这时调用方传入链路档，发送端在已经赢过的行之间切换，不在组件里测 RTT。
   - 若所有链路上都是同一行赢：不做 `link`，默认就是那一行。
   - 若某个链路档上 `T` 仍比 raw 差：该档改为发 raw。压缩在这条链路上增加了服务时间。
6. 补数据的时机由记分板决定，不在第 1 步之前平行开一套采集。
   - 若当前胜者的优势主要来自少编码 JPEG 和随机文件：先补视频和已经压过的音频，再确认退避没有误伤。补完后 wire 变大，回到第 2 步的退避参数，只改一个。
   - 若当前胜者要靠 FAT：补有空洞的 FAT，以及一条写满的 exFAT FAT。若碎片 FAT 不再被当成表，Go 把整个区域退避掉、wire 回到 1.0：下一步改表检测，不改退避倍数。
   - 元数据账本在有 NTFS 的编码时间之前不算完成。补一份留在虚拟机上的 NTFS，把 MFT、位图、日志的时间写进与现有 19 列相同的 TSV。若 level 1 的 `T` 已经接近 oracle，不为 MFT 单开字典。
   - 字典只在两个条件同时成立时做：4 KiB 元数据在 trace 里占比高，并且 level 1 的 `T / T_oracle` 仍然明显大于 1。当前 MFT 比率大约 0.03–0.14，不满足第二条。
7. 切片 trace 的胜者在第 6 步补过的数据上仍然成立之后，再考虑 BackendRust 的 `(op, offset, len)` 采集。采集前先单独确认记录格式和挂点。换上真实顺序后记分板不变。
   - 若真实顺序让退避在混合区域里被反复清零，`T` 退回 `by-len`：把区域从 1 MiB 改小，只改这一个参数再跑。
   - 若真实顺序和切片顺序的胜者相同：停止改算法，进入第 8 步。
8. 替换线上。条件是：声明格子上 `T / T_by-len` 低于 1，保护格子不超过 1.02，两侧默认策略都已在记分板上选定，双方解码都改为 compact。然后按 `compact/docs/integration.md`：先接解码，再接编码，再删除原来的按长度试 zstd。条件不满足时，线上保持现状。

还没写出来的算法，包括按区域记住上次划算的码、编码中途发现不缩小就停、用滑动平均估计编码耗时，都作为第 2 步之后的新行插入。插入位置由它要赢的格子决定：动的是「试不试」就跟在 `probe` 后面，动的是「表区域用哪个码」就跟在 `table-strong` 后面，动的是「按链路换行」就跟在 `link` 旁边。每行仍用同一张记分板，一次只改一个因素。不按 zstd 的 1–10 级做 AIMD：klauspost 的 1–5 级是同一个快速编码器，10 级才换算法，减半从 10 落到 5 之后加 1 走不回 10。滑动平均可以用来估计耗时，估计完仍要落成记分板上的一行，而不是在级别上连续加减。

## 实现细节

记分板放在 compact 的 bench 回放里，不进生产依赖。Rust 和 Go 各有一份策略接口，由回放驱动调用。

```text
send(offset, bytes, budget) -> (code, body)
recv(code, body, length) -> bytes
```

`send` 内部最多编码一次，调用方直接发送这次的 body。返回 raw 时发送原始字节。`recv` 只解码。每张盘一个策略对象，区域记录只放在这个对象里。`classify` 继续无状态，不保存区域。

trace 是有序的 `(offset, length, sha256, bin 路径)`。bin 留在 `C:\corpus\slices`。仓库里提交清单哈希、记分板 TSV 和当时的基线 `T`。第一版区域按切片的区域名分开，每个区域一个 1 MiB 段，段内偏移按窗口序号乘窗口长度。

格子是编码器 × 账本 × 链路 × 在途深度。编码器是 Go 和 Rust。账本是元数据（4 KiB 窗口等权）和文件字节（「当前现状」里的混合比例）。链路是 lan 1 Gbps / 0.2 ms、broadband 100 Mbps / 20 ms、mobile 20 Mbps / 50 ms、poor 5 Mbps / 120 ms。深度是 1 和 8。

depth 1：

```text
T = Σ (encode_ns + wire_bytes × 8 / bandwidth + rtt + decode_ns)
```

depth 8：

```text
T = max(Σ encode_ns + Σ decode_ns, Σ wire_bytes × 8 / bandwidth) + rtt × ceil(请求数 / 8)
```

模型不包含 TCP 分段、延迟 ACK、丢包和拥塞窗口。报告同时写 `T` 和 `G = logical_bytes / T`，比较时看 `T`。每个格子附带 wire 字节、编码次数和回退次数，这些数只解释 `T`。`T` 没变则这行不算赢。

对照三列跑同一条 trace。`by-len` 是基线，结果写成 `T / T_by-len`。raw 是压缩关闭。oracle 在每个窗口上、在已经有耗时的候选里，选服务时间最低且过了收益线的码，不考虑区域记忆。有状态策略可以在编码次数上少于 oracle。wire 字节不以超过 oracle 为目标。时间用中位数；低于 2 µs 的样本不参与比较。wire 字节必须可重复。

像分配表的检测与现在的 `RegionPolicy` 相同：至少 32 个 little-endian `u32`，相邻差分的众数不少于一半。区域大小默认 1 MiB，退避从 1 起倍增，上限 128。成功或 solid-byte 清掉该区域。短于 1 KiB 的载荷不试压缩，也不记入区域。

中间的乱序队列只属于测试。它推迟或打乱 frame，不修改压缩码，它的等待时间不加进 `T`。

`compact/docs/policy.md` 里「策略无状态、两侧 select 必须逐条一致」只覆盖现在的 `select`。`send` 的行为以本 TODO 和代码为准。实现改动 `select` 的对外约定时，同步改那份文档，不在这里再写一份平行规则。

虚拟机磁盘保持挂载。管理权限看不见 `Z:`，要拷文件时用普通会话先拷到 `C:\corpus`。不要删除 `C:\corpus`。

## 测试工作

单元测试继续覆盖编解码往返、收益线、畸形输入，以及码 `0`、`1`、`2`、`3`、`4`、`255` 的解码。`select` 的现有分档测试保持通过，直到某一行记分板胜者替换了默认发送。

策略测试用注入的编码长度和真实编码器两条路径：

- 同一段偏移、载荷和编码长度，两次运行得到同一个码。
- 随机窗口失败后跳过下一次试压缩，成功或 solid-byte 之后重新开始试。
- 连续簇号在 Go 上 level 1 和 level 3 回 raw，且退避计数保持 0；在 Rust 上同一条链能过收益线。
- 短于 1 KiB 的载荷不调用编码器，也不改变区域记录。
- 乱序到达的 frame 解回的字节与发送前一致。

记分板测试：

- 同一清单、同一策略、同一编码器，wire 字节两次运行一致。
- raw、`by-len`、oracle 三列都能在四条链路和两种深度上产出 `T`。
- 一条被标成「要赢」的格子若 `T` 没有下降，测试报告把它标成未接受，不把编码次数下降写成通过。
- flate 行在缺少编码时间时拒绝出场，而不是把时间当成 0。

真实切片不进 `cargo test` 的默认夹具。记分板回放读取清单路径；路径不存在时跳过并写明没跑，不改用合成 80 条冒充。合成 80 条只留在原来的 `compact-bench` 矩阵里。

命令：

```text
cd compact/rust && cargo test
cd compact/go && go test ./...
```

记分板的发布命令在回放实现时加进 `compact-bench`，输出 TSV 写到调用方指定的路径，默认不写进仓库。

## 开发原则约束

本轮遵循 [`docs/development/development-principles.md`](../development/development-principles.md)。不在本 TODO 里另写、改写或摘录一套原则。
