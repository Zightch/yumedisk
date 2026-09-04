# 已信任签名的驱动二进制（发行用）

把**已经由代签/WHQL 等路径签好、可被目标系统认可**的驱动放到这里：

- `YumeDiskSCSI.sys`
- `YumeDiskKMDF.sys`

## 打包时会发生什么

`windows/setup/build.ps1` 会：

1. 从各驱动 `x64/Release/<Package>/` 取 INF 等包骨架
2. 用本目录的 `.sys` **覆盖**包内同名文件（**不会**再用测试证重签这些 `.sys`）
3. 对每个包目录执行 **Inf2Cat** 生成与当前文件一致的 `.cat`
4. 用 `YumeDiskCert` 在 `CurrentUser\My` 中的证书私钥签名 `.cat`
5. 在包根放入 `YumeDiskDriver.cer`

这些 `.sys` **不要提交到 git**（已由 `windows/setup/.gitignore` 忽略）。
