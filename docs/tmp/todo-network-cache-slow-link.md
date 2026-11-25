# 慢链路下 cache 开导致挂载/识别变慢 TODO

状态：已记录，未修复（2026-11-18）。

## 目标要求

- 1 Mbps 双向限速、卷已经是 NTFS 时，开 cache 的盘符出现时间不超过关 cache 的同场景时间。
- 挂载窗口内的上行字节不再被 32 KiB 块粒度和 read-modify-write 放大。
- 只限下行时 cache 的现状（下行字节更少）在修复后仍然成立。

## 当前现状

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

原因：

1. 缓存块固定 32 KiB（`cache/src/config.rs:43`）。4 KiB 的 NTFS 元数据读会整块
   `LoadRemote`（`foreground.rs` 的 `ReadBlockAction::LoadRemote`）。
2. 小写先合并进 pre-write；块没写满时，物化要 `execute_right_read` 把整块读回、
   覆盖后写 temp（`worker.rs` 的 `drain_pre_write_to_temp` / `materialize_pre_write_*`），
   即 read-modify-write。
3. 脏块按 32 KiB 回写（`flush_active_temp`），挂载期间的小写全部放大成整块写。
4. 1 Mbps 上 32 KiB ≈ 0.26 s；一次 RMW ≈ 0.5 s。挂载的元数据写是同步/有序的，
   盘符要等这些写完成，于是被上行链路拖慢。
5. 只限下行时 cache 反而略快：32 KiB 块覆盖多次 4 KiB 读，下行字节更少。

## 工作内容

1. 先确认现场限速方向：同时记录限速方向（仅下行 / 双向）、cache 开关和盘符出现时间，只限下行不应出现该现象。
2. 从 `cache/src/config.rs` 的 `block_size_bytes` 往下核对读整块、RMW 物化和回写三处是否都读这个值，确认没有第二处块大小常量。
3. 在下面「实现细节」的方向里选定一种，只保留该实现。
4. 用同一套环境（vm_win11 + rust-cli + 2 GiB 文件盘 + tc 限速）重跑「当前现状」的两张表，并记录新数据。

## 实现细节

候选修复方向（未定，选定一种后删除其余方向）：

- 慢链路自动降块（4–8 KiB），或按 B_hat 选块大小；
- 小写走写穿 / 满块再回写，物化时只写覆盖区间而不是整块 RMW；
- 挂载识别阶段临时旁路 cache，识别完成再切回。

涉及位置：

- `cache/src/config.rs:43`：`NetworkCacheDefaults::block_size_bytes`，默认 32 KiB，是块大小的唯一配置来源；`cache/src` 内没有第二处 32 KiB 常量。
- `foreground.rs`：`ReadBlockAction::LoadRemote` 按整块读。
- `worker.rs`：`drain_pre_write_to_temp` / `materialize_pre_write_*` 做 read-modify-write，`flush_active_temp` 按整块回写。

改块大小时三处一起变：读整块的下行字节、RMW 的读写字节、回写粒度都来自同一个 `block_size_bytes`。

## 测试工作

- 复现环境：vm_win11 + rust-cli，2 GiB 文件盘，NTFS 卷，每轮恢复同一份干净镜像；tc 同时限 `ens36` egress 与 ingress/ifb0。
- 指标：`Get-Disk` 出现磁盘 1 → NTFS 卷与盘符出现的时间；同时统计挂载窗口内上行和下行字节。
- 用例：仅下行 1 Mbps + 干净 NTFS、双向 1 Mbps + 干净 NTFS、双向 1 Mbps + 脏 NTFS 镜像，各按「当前现状」表的轮次记录。
- 修复后与「当前现状」两张表对比，确认双向限速下 cache=true 不慢于 cache=false，且仅下行场景的 cache 收益仍在。

复现命令（参考）：

```bash
# vm_debian
tc qdisc add dev ens36 root tbf rate 1mbit burst 32kbit latency 400ms
modprobe ifb numifbs=1; ip link set ifb0 up
tc qdisc add dev ens36 handle ffff: ingress
tc qdisc add dev ifb0 root tbf rate 1mbit burst 32kbit latency 400ms
tc filter add dev ens36 parent ffff: protocol ip u32 match u32 0 0 \
    action mirred egress redirect dev ifb0
```

## 开发原则

1. 极简核心：只改 cache 决定块大小和写回粒度的这一条路径，先做通一个方向（例如慢链路降块），不同时铺开三种方案。UI 部分本轮不涉及。
2. 激进更新：选定方向后直接替换现有 32 KiB 整块读写逻辑，不保留旧行为与开关并存的第二条路径。
3. 单一来源：块大小只有 `NetworkCacheDefaults::block_size_bytes` 一个持有者，读整块、RMW 物化、回写都读它，不各自缓存一份。
4. 边界检查：慢链路判定和块大小选择在 cache 配置入口一次算清，worker 内部不重复判断链路状态。
5. 结构重构与层次依赖：改动限制在 `cache` crate 内部，块选择职责不上移到 `host-media` 或 `BackendRust`；不新增中转层。
6. 删除优先：修复方向确定后，删除不再使用的整块 RMW 分支或旁路分支，不叠加新旧两套。
7. 测试覆盖：补慢链路下 4K 小写、块边界和 RMW 覆盖区间的测试；原有 cache 读写测试继续通过。
8. 文档跟随实现：实现后同步 `docs/projects/cache/` 里块大小和写回路径的描述；本轮只记录待办，不改正式文档主线。
9. 语言风格：本文档和代码注释沿用 cache / worker / pre-write 等现有术语，写具体动作和可观察结果，不新增比喻性说法。

轮次级约束：本轮只登记待办，不修改 `cache` 代码，不改 `docs/projects/cache/` 的正式描述。
