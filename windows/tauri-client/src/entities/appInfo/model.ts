// 客户端版本号，当前按字符串维护（例如 alpha6.0），不拆成点分十进制数字。
// 与安装包版本 windows/setup/version.txt 保持同步，改一处必须同时改另一处。
export const CLIENT_VERSION = "alpha6.0";

export interface ComponentVersionSnapshot {
  appkernelVersionText: string;
  kmdfVersionText: string;
  scsiVersionText: string;
}
