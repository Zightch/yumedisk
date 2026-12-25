// 客户端版本号，当前按字符串维护（例如 alpha6.0），不拆成点分十进制数字。
// 与安装包版本 windows/setup/config.txt 的 version 保持同步，改一处必须同时改另一处。
export const CLIENT_VERSION = "alpha6.4";

export interface ComponentVersionSnapshot {
  appkernelVersionText: string;
  /* 驱动版本以 KMDF 为准；SCSI 子驱动只在建盘时校验，不单独展示。 */
  driverVersionText: string;
}
