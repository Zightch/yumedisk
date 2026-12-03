const BYTE_UNITS = ["B", "KB", "MB", "GB", "TB", "PB"] as const;

export function formatBytes(value: number): string {
  if (value <= 0) {
    return "0 B";
  }

  let index = 0;
  let size = value;

  while (size >= 1024 && index < BYTE_UNITS.length - 1) {
    size /= 1024;
    index += 1;
  }

  const text = size >= 100 || index === 0 ? size.toFixed(0) : size.toFixed(1);
  return `${text} ${BYTE_UNITS[index]}`;
}
