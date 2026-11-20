# 慢链路下 cache 开导致挂载/识别变慢 TODO

状态：已记录，未修复（2026-11-18）。

## 现象

1 Mbps 双向限速、卷已经是 NTFS 时，开 cache 比关 cache 更晚出现盘符：

| 场景 | cache=false | cache=true |
| --- | ---: | ---: |
| 仅下行 1 Mbps，干净 NTFS | 572 ms | 406 ms |
| 双向 1 Mbps，干净 NTFS | 763 / 681 ms | 2262 ms |
| 双向 1 Mbps，脏 NTFS 镜像 | 760 / 821 ms | 1480 / 1670 ms |

（指标：`Get-Disk` 出现磁盘 1 → NTFS 卷与盘符出现；vm_win11 + rust-cli，
2 GiB 文件盘，每轮恢复同一份干净镜像；tc 同时限 `ens36` egress 与 ingress/ifb0。）

挂载窗口内链路字节（干净镜像）：

| 方向 | cache=false | cache=true |
| --- | ---: | ---: |
| 上行（客户端→服务端） | ~90 KB | ~505 KB |
| 下行（服务端→客户端） | ~81 KB | ~51 KB |

## 原因

1. 缓存块固定 32 KiB（`cache/src/config.rs:43`）。4 KiB 的 NTFS 元数据读会整块
   `LoadRemote`（`foreground.rs` 的 `ReadBlockAction::LoadRemote`）。
2. 小写先合并进 pre-write；块没写满时，物化要 `execute_right_read` 把整块读回、
   覆盖后写 temp（`worker.rs` 的 `drain_pre_write_to_temp` / `materialize_pre_write_*`），
   即 read-modify-write。
3. 脏块按 32 KiB 回写（`flush_active_temp`），挂载期间的小写全部放大成整块写。
4. 1 Mbps 上 32 KiB ≈ 0.26 s；一次 RMW ≈ 0.5 s。挂载的元数据写是同步/有序的，
   盘符要等这些写完成，于是被上行链路拖慢。
5. 只限下行时 cache 反而略快：32 KiB 块覆盖多次 4 KiB 读，下行字节更少。

## 可选修复方向（未定）

- 慢链路自动降块（4–8 KiB），或按 B_hat 选块大小；
- 小写走写穿 / 满块再回写，物化时只写覆盖区间而不是整块 RMW；
- 挂载识别阶段临时旁路 cache，识别完成再切回；
- 先确认现场限速方向：只限下行不应出现该现象。

## 复现命令（参考）

```bash
# vm_debian
tc qdisc add dev ens36 root tbf rate 1mbit burst 32kbit latency 400ms
modprobe ifb numifbs=1; ip link set ifb0 up
tc qdisc add dev ens36 handle ffff: ingress
tc qdisc add dev ifb0 root tbf rate 1mbit burst 32kbit latency 400ms
tc filter add dev ens36 parent ffff: protocol ip u32 match u32 0 0 \
    action mirred egress redirect dev ifb0
```
