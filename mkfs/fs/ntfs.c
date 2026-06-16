#include "formatter.h"
#include "ntfs/ntfs.h"

mkfs_status mkfs_format_ntfs(mkfs_file* volume_file, const mkfs_options* options, const mkfs_volume_info* volume) {
    return ntfs_format_volume(volume_file, options, volume);
}
