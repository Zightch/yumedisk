# YumeDiskSCSI

Storport 虚拟磁盘驱动。

## 本地开发构建

需要 Visual Studio 2026 和 WDK 10.0.28000.0。

```text
msbuild windows\YumeDiskSCSI\YumeDiskSCSI.sln /t:Rebuild /p:Configuration=Release /p:Platform=x64 /p:ApiValidator_Enable=false
```

构建后 `windows/shared/YumeDriverSelfSign.*` 会用 `YumeDiskCert` 在 `CurrentUser\My` 中的证书给 `.sys` / `.cat` 签名，便于开发机自测。

## 发行打包

发行包**不以**本目录自签 `.sys` 为准。固定流程：

1. 将已信任签名的 `YumeDiskSCSI.sys` 放到 `windows/setup/sys/`
2. 运行 `windows/setup/build.ps1`（会取本项目 Release 包中的 INF，覆盖 sys，Inf2Cat，再签 cat）

详见 `windows/YumeDiskCert/README.md` 与 `windows/setup/README.md`。
