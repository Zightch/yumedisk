#include "formatter.h"
#include "ntfs/ntfs.h"

mkfs_status mkfs_format_ntfs(mkfs_media* media, const mkfs_options* options, const mkfs_layout* layout) {
    return ntfs_format_volume(media, options, layout);
}
