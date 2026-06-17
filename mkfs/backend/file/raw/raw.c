#include "raw.h"

#include <img-format/imgfmt_raw.h>

mkfs_status img_raw_file_open(img_io* host_io, img_file* raw_file) {
    return imgfmt_raw_file_open(host_io, raw_file);
}
