#include "formatter.h"
#include "ntfs/ntfs.h"

mkfs_status mkfs_format_ntfs(mkfs_io* volume_io, const mkfs_options* options, const mkfs_volume_info* volume) {
    return ntfs_format_volume(volume_io, options, volume);
}
