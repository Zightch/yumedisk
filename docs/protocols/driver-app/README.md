# 驱动 / App 协议

## 定位

这里定义 `AppKernel`、`YumeDiskKMDF`、`YumeDiskSCSI` 之间的正式契约。

## 范围

- session 建立与销毁
- `POST_READ_SLOT`
- `POST_WRITE_SLOT`
- `READ_ACK`
- `WRITE_ACK_BATCH`
- 清理与失效语义

## 当前口径

- 数据面只保留一条 app-owned slot queue
- `POST_WRITE_SLOT` 只提交写槽，不捎带 ACK
- 写确认统一通过 `WRITE_ACK_BATCH`
- 旧 `WAIT_EVENT` 模型只保留为历史背景
