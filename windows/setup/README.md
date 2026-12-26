# YumeDisk Windows 安装包

本目录用 Inno Setup 打出安装程序，并复用 `driver-setup-core` / `setup-helper` 完成证书与驱动安装、协议注册、升级备份/切换/恢复与失败回滚。

证书与驱动签名的说明见 [`../YumeDiskCert/README.md`](../YumeDiskCert/README.md)。

## 发行驱动包固定流程

```text
系统证书库生成自签码签证书
        │
        ▼
导出 YumeDiskDriver.cer（私钥留在 CurrentUser\My）
        │
        ▼
放入已信任签名的 YumeDiskSCSI.sys / YumeDiskKMDF.sys 到 setup/sys/
        │
        ▼
build.ps1：Release INF 骨架 + 覆盖 sys
        │
        ▼
Inf2Cat 生成与当前文件一致的 .cat
        │
        ▼
用证书库私钥签名 .cat（不重签已代签的 .sys）
        │
        ▼
output/drivers/ 作为 package-root（含根目录 cer）
```

要点：

- **不要**只换 `.sys` 却沿用旧 `.cat`
- **不要**用测试自签证覆盖第三方已签好的 `.sys`
- 安装时先信任包根 `.cer`，再 `SetupCopyOEMInf` / 绑定设备

## 产物

```text
output/
  drivers/                  # 可直接给 devtidy 用的 package-root
    YumeDiskDriver.cer
    YumeDiskSCSI/
    YumeDiskKMDF/
    YumeDiskDisk/
  YumeDisk-Setup-<ver>.exe  # 安装包（需本机有 Inno Setup）
  setup-helper.exe
```

## 前置条件

1. Release|x64 构建过 `YumeDiskSCSI`、`YumeDiskKMDF`（`driver=source` 直接使用这份产物）
2. Release 构建 `tauri-client.exe`；`img_host` 的构建脚本会把 `yumedisk-img.*.dll`（至少包含 `yumedisk-img.vdi.dll`）复制到 `tauri-client.exe` 同目录，安装包会从该目录一并打包到 `{app}`
3. 证书：`windows/YumeDiskCert/driver/YumeDiskDriver.cer` 始终作为信任材料打进包根；`driver=vendor` 还需要私钥在 `CurrentUser\My`（否则先跑 `New-YumeDiskDriverCert.ps1`）
4. `driver=vendor`：放入已签好的 `windows/setup/sys/YumeDiskSCSI.sys`、`YumeDiskKMDF.sys`，并安装 Windows Kits 10.0.28000.0（`Inf2Cat.exe`、`signtool.exe`）
5. （打安装包时）Inno Setup 6；可选 WebView2 离线安装器放到 `vendor/`
6. 本地配置：复制 `config.example.txt` → `config.txt`（`config.txt` 已被 gitignore）

## 配置

```powershell
Copy-Item windows\setup\config.example.txt windows\setup\config.txt
# 编辑 config.txt
```

`config.txt` 一行一个 `key=value`，`#` 开头为注释：

```ini
version=alpha6.4
driver=source
```

- `version`：安装包版本号。它是纯字符串，直接用于产物文件名和安装程序版本。
- `driver`：驱动打包来源开关。
  - `source`：直接使用 `windows/YumeDiskSCSI/x64/Release/` 与
    `windows/YumeDiskKMDF/x64/Release/` 的 INF、sys、cat，组装 `YumeDiskSCSI`、
    `YumeDiskKMDF`、`YumeDiskDisk` 三个包，不做 Inf2Cat，也不重新签名。
  - `vendor`：三个包的 INF 仍取 Release，`YumeDiskSCSI` / `YumeDiskKMDF` 的 sys 换成
    `setup/sys/` 里代签好的版本，随后 Inf2Cat 重新生成 cat，并用 `CurrentUser\My` 里的
    私钥签名。`setup/sys/` 里现在的代签结果走的是旧 cross-signing 交叉签名（证书有效期
    2013–2014），在已转入强制模式的 Windows Driver Policy 机器上会被拦成 Code 39，见下文
    「安装后设备报 Code 39」。
- 临时覆盖：`build.ps1 -Version alpha6.4 -Driver vendor`。

版本号与客户端「关于」页的 `CLIENT_VERSION`（`windows/tauri-client/src/entities/appInfo/model.ts`）是同一个发布版本，必须同步改成相同的字符串，且都是纯字符串（如 `alpha6.4`）而不是点分十进制整数。只有明确要求升级到某个版本时才修改，其余时候保持当前值。

产物文件名：`output/YumeDisk-Setup-<version>.exe`

图像格式插件：`build.ps1` 调用 ISCC 前会检查 `tauri-client.exe` 同目录存在 `yumedisk-img.vdi.dll`，并以 `/DPluginsDir=<目录>` 把 `yumedisk-img.*.dll` 一并装到 `{app}`。缺少插件时脚本给出明确错误，避免打出没有可用文件格式插件的安装包。

## 构建

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File windows\setup\build.ps1
```

常用参数：

- `-SkipInno`：只组装 `output/drivers`，不编译安装包
- `-SkipHelperBuild`：不重建 helper
- `-Version <ver>`：覆盖 `config.txt` 的 `version`
- `-Driver <source|vendor>`：覆盖 `config.txt` 的 `driver`

单独验证驱动包：

```powershell
devtidy install --package-root windows\setup\output\drivers
```

## 安装前检查

向导创建之前（`InitializeSetup`）依次检查：

1. **驱动占用**：`setup-helper driver-version` 枚举 `GUID_YUMEDISK_CONTROL` 接口并尝试
   `CreateFile`。KMDF 的 `ControlSessionTryOpen` 是独占的，任何进程还持有控制设备时
   打开会以 `ERROR_SHARING_VIOLATION` / `ERROR_BUSY` 失败，helper 输出 `busy`。此时弹出只有「确定」的
   提示，确认后退出安装程序。这一条覆盖 `tauri-client`、`rust-cli` 和调试工具，不按进程名判断。
2. **驱动版本**：同一个命令向 KMDF 控制设备发送 `YumeDiskCommandQueryKmdfInfo`，
   读回 `VersionBe`。
   - 没有控制接口（未装驱动）→ 直接继续。
   - 与安装包版本一致 → 直接继续。
   - 不一致或查询失败 → 提示已安装版本与包内版本，询问是否卸载。选「否」退出；
     选「是」继续向导，仅在确认安装、复查占用和 WebView2、完成备份后切换驱动。

`QueryKmdfInfo` 使用固定响应结构，不含旧结构兼容：旧 AppKernel 查询新 KMDF 会因输出缓冲不足得到
`STATUS_BUFFER_TOO_SMALL`，新 AppKernel 搭旧 KMDF 会因响应长度校验失败。不要混用不同版本的驱动、
AppKernel 和客户端；失败时用安装程序完整卸载后重装。

包内驱动版本由 `build.ps1` 从 `windows/shared/yumedisk_proto.h` 的
`YUMEDISK_COMPONENT_VERSION_BE` 解析后以 `/DDriverComponentVersion=...` 传给 ISCC，
不单独维护。同一个版本号也由驱动工程写进各 INF 的 `DriverVer` 版本位，因此设备
管理器显示的“驱动程序版本”与 `VersionBe` 一致，日期位仍取构建日期。
`driver-version` 在无接口时输出 `none`，设备被占用时输出 `busy`，
其余失败输出 `unknown`。

## 安装后设备报 Code 39

安装向导成功、设备实例也创建了，但设备管理器里 `YumeDiskSCSI` / `YumeDiskKMDF` 显示
Code 39（`CM_PROB_DRIVER_FAILED_LOAD`），Kernel-PnP 事件 219 状态 `0xC000026C`，
代码完整性日志出现 3077：这不是安装包或证书的问题，是本机 Windows Driver Policy 已转入
强制模式，把旧交叉签名的驱动当成未签名拦截了。

- 原因、事件字段和排除项见
  [驱动内核组件测试范围 §驱动加载被 Code 39 拦截](../../docs/projects/driver/testing.md#驱动加载被-code-39-拦截)。
- 开发机 / 测试机处理：运行 `windows/shared/Remove-WindowsDriverPolicy.ps1`
  （默认演练，`-Apply` 备份并删除，重启生效），或双击同目录
  `一键解除驱动安装限制.bat`。
- 对外分发必须改用 WHQL / attestation 签名；该脚本只用于本机临时恢复。

## 安装 / 卸载语义摘要

- 安装前清理：首次安装和覆盖安装均在备份成功后、新驱动入库前，按新旧硬件 ID 清理并复查 YumeDisk 设备实例。即使旧版已卸载、总线和驱动包均不存在，也会清理断开的磁盘和适配器。清理失败时停止安装并尝试恢复旧驱动。历史节点较多时，首次清理可能耗时较长。
- 安装备份：在 PrepareToInstall 解包到临时目录，备份受管文件、协议命令、DriverStore 中匹配的全部包和当前总线绑定，按指纹分别保存两个证书库的信任状态。无法确定旧绑定或备份失败时不移除旧驱动。
- 切换失败：安装器立即执行 restore，恢复原有信任、全部旧包、总线绑定和协议。切换成功后若文件复制中止，在安装器退出时恢复受管文件与驱动。恢复失败会尝试保留备份并报告路径。OEM 编号可变；不回滚 WebView2，不保证断电或强杀后的自动恢复。
- 普通卸载与 purge：先移除总线，再按硬件 ID 清理磁盘和适配器（包括历史实例）并复查，按原始 INF/CAT 标识移除包，经 SCM 删除已停止且映像路径匹配的驱动服务。最后清理证书、协议和应用文件，保留用户配置。失败时保留卸载入口。
