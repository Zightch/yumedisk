# Tauri 网络操作人工测试矩阵

本文档是 `tauri-client` 完成矩阵运行时迁移后的人工验收清单，只描述待执行测试，不记录通过结论。

## 测试对象

准备以下远端盘关系：

- `A`：endpoint `E1` 上的已配置盘，可自动挂载。
- `A-duplicate`：与 `A` 使用相同 `server_url + remote_disk_id` 的导入或添加输入。
- `B`：endpoint `E1` 上与 `A` 不同的盘。
- `C`：不同 endpoint `E2` 上的盘。

每轮先记录卡片、盘符、配置和服务端连接数。失败用例完成后必须取消残留 draft/preview，并确认可以立即
重试，不能依赖退出 Tauri 恢复。

## 矩阵

| 编号 | 输入关系 | 前置状态 | 操作窗口 | 预期 UI 与结果 | 预期运行时 |
| --- | --- | --- | --- | --- | --- |
| M01 | 重连 + 重扫，同盘 | `A` 已挂载 | 停止 `E1`，`A` 显示重连中时点击重扫，再恢复服务 | 卡片和盘符保留；重扫提示已提交；恢复后重连标记消失 | `A` 仍为一个 logical session、一个 target；不得新建第二条 TCP |
| M02 | 重连 + 重扫，同 endpoint 不同盘 | `A/B` 已挂载 | 停止 `E1` 后连续点击重扫 | 两盘都保持挂载并显示重连中；重复重扫不叠加任务 | `E1` 只有一个 reconnect owner；两盘各一个 logical session/target |
| M03 | 重连 + 添加，同 endpoint 新盘 | `A` 重连中 | 创建指向 `E1` 的 draft 并添加 `B`，随后恢复 `E1` | 操作可等待现有恢复或给出可重试失败；`A` 不得掉盘；恢复后重试可成功 | 不得为添加建立第二条 endpoint connection；成功时只增加 `B` session |
| M04 | 重连 + 导入，同盘 | `A` 重连中 | 导入 `A-duplicate` 并确认 | 已有 `A` 始终保留；导入准备可等待/失败，确认必须稳定报重复 | 不覆盖 `A` 的 logical session、target 或配置；无第二 endpoint connection |
| M05 | 重连 + 导入，同 endpoint 不同盘 | `A` 重连中 | 导入 `B`，恢复 `E1` 后确认 | `A` 保持；`B` 成功或失败后可重试；预览取消可立即收净 | 成功只新增一个 `B` logical session；取消/失败不遗留 session |
| M06 | 重连 + 添加，不同 endpoint | `A@E1` 重连中 | 同时添加 `C@E2` | `C` 不等待 `E1`，可独立完成；`A` 继续显示重连中 | `E1/E2` 各自一个连接 owner，互不串行阻塞 |
| M07 | 重扫 + 添加，同盘 | 已配置 `A` 离线 | 点击重扫后立即在 draft 添加 `A-duplicate` | 添加稳定报重复；原卡片重连中状态由重扫结果收束 | 只保留原配置对应 session；迟到重扫不得覆盖新状态 |
| M08 | 重扫 + 添加，同 endpoint 不同盘 | `A@E1` 离线，`B` 未配置 | 重扫提交后立即添加 `B` | 两个操作都可独立收束；无全局“重扫中禁止操作” | 共用 `E1`；`A/B` 各至多一个 logical session |
| M09 | 重扫 + 导入，同盘 | 已配置 `A` 离线 | 重扫提交后导入并确认 `A-duplicate` | 确认报重复，原盘结果不被 preview 覆盖 | 取消 preview 后无临时 session；原 session/target 数量不变 |
| M10 | 重扫 + 删除，同盘 | `A` 未挂载且离线 | 重扫提交后立即删除 `A`，等待后台结果 | 卡片删除后不得重新出现 | 迟到结果关闭自己的 session并释放预留，不重建配置或 target |
| M11 | 添加 + 导入，同盘 | `A` 尚未配置 | draft 添加与导入确认尽量同时执行 | 只允许一个提交成功；失败方显示稳定重复冲突 | 最终一个 `DiskRuntime`、一个 opened logical session、零孤儿 session |
| M12 | 两个导入，同盘 | `A` 尚未配置 | 连续触发两个 `A` preview，依次确认 | 第一个成功；第二个确认报重复且可取消 | 一个正式配置/session；取消第二个后临时 session 清零 |
| M13 | 两个添加 draft，同盘 | `A` 尚未配置 | 两个 draft 都添加 `A` | 只允许一个 draft 持有该盘；失败 draft 可继续操作或取消 | 全局 draft/正式状态中该远端盘键只出现一次 |
| M14 | 添加 + 导入，backend 冲突 | 同一 backend 的 `rw/ro` 领盘码 | 并发添加和导入后分别提交 | 按当前 backend 唯一规则只允许一个；不得静默覆盖 | 最终只有一个 backend owner 和一个正式 session |
| M15 | 不同 endpoint 并行 | `B@E1`、`C@E2` 均未配置 | 同时添加/导入，或同时重扫两个离线 endpoint | 两侧状态独立刷新，一侧慢或失败不阻塞另一侧 | 两个 endpoint 可并行 connect/auth/open，各自独立回收 |
| M16 | 失败后恢复操作 | 任一添加/导入/重扫在断网时失败 | 恢复网络后不重启 Tauri，重新执行原操作 | 不残留永久 loading/重连标记；第二次操作正常完成 | pending rescan、preview session、draft session 和 endpoint acquire 均已收净 |

## 数据完整性附加检查

对 M01 或 M02 同时执行一个持续写文件任务：服务端中断期间写入进程应等待，服务恢复后原写入继续。
写完后比较源文件和盘内文件的大小、SHA-256；随后执行一次新文件读写，排除仅恢复卡片或盘符而数据面
没有恢复。测试结束时再关闭 Tauri，确认重连中退出也能有界完成。
