# devtidy 输出说明

`devtidy` 向标准输出/标准错误打印 UTF-8 友好日志（非 JSON）。

## 格式

- 信息：`[信息] ...`（stdout）
- 错误：`[错误] ...`（stderr）
- 带设备名：`[信息][YumeDiskSCSI] ...` / `[错误][YumeDiskKMDF] ...`

## 命令

```text
devtidy install [--package-root <路径>]
devtidy uninstall [--package-root <路径>]
devtidy purge [--package-root <路径>]
```

未指定 `--package-root` 时，默认使用 `devtidy.exe` 所在目录。

## 期望包布局

```text
<packageRoot>/
  YumeDiskDriver.cer          # 发行包通常需要：安装到 Root + TrustedPublisher
  YumeDiskSCSI/
    *.sys *.inf *.cat
  YumeDiskKMDF/
    *.sys *.inf *.cat
  YumeDiskDisk/               # 可选，存在时必须完整
    YumeDiskDisk.inf YumeDiskDisk.cat
```

- 包根有且仅有一个 `.cer`：自签名信任模式，会安装/移除该证书
- 包根没有 `.cer`：跳过证书安装（要求包内签名已能被系统直接信任）
- `YumeDiskSCSI/`、`YumeDiskKMDF/` 子目录内是否存在 `.cer` 不检查、不读取、不影响结果
- `.cat` 必须与当前 `.sys`/`.inf` 哈希一致（最终 sys 定稿后 Inf2Cat，再签 cat）
- 没有包内证书时，清理仅使用历史发行证书的固定指纹，不按主题名删除。

- 普通卸载与 `purge` 都清理已断开的磁盘、SCSI 子设备历史实例，按硬件 ID 复查，并移除已停止且映像路径匹配的产品驱动服务。

发行组装说明见 `windows/YumeDiskCert/README.md` 与 `windows/setup/README.md`。

## 常见日志含义

| 日志关键词 | 含义 |
| --- | --- |
| 驱动包目录 | 本次使用的包根路径 |
| 证书模式 | 自签名或正式签名 |
| 已安装证书 / 证书已存在 | 证书写入或已在存储区中 |
| 驱动包已就绪 | INF 已入库或本来就在驱动存储中 |
| 设备已创建 / 保留设备实例 | 设备创建或去重后保留主实例 |
| 匹配设备数 | 卸载设备实例 |
| 已卸载驱动包 | 按原始 INF / CAT 文件名 匹配到的 `oemXX.inf`（非写死编号）从驱动存储移除 |
| 完成：成功 / 完成：失败 | 本次命令汇总结果 |
| 错误码 0x........ | Win32 / SetupAPI 原始错误码；无系统文案时会直接以错误码为主显示 |

设备已创建、devtidy 也报“完成：成功”，但设备管理器随后显示 Code 39
（`CM_PROB_DRIVER_FAILED_LOAD`）时，安装步骤本身没有失败：是本机 Windows Driver Policy
把旧签名驱动拦在了加载阶段。处理见
[驱动内核组件测试范围 §驱动加载被 Code 39 拦截](../../docs/projects/driver/testing.md#驱动加载被-code-39-拦截)。
