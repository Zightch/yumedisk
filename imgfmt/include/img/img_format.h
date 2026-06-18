#ifndef IMG_PUBLIC_FORMAT_H
#define IMG_PUBLIC_FORMAT_H

typedef enum img_format_kind {
    IMG_FORMAT_AUTO = 0,
    IMG_FORMAT_RAW = 1,
    IMG_FORMAT_VDI = 2,
    IMG_FORMAT_VMDK = 3,
    IMG_FORMAT_VHD = 4,
    IMG_FORMAT_VHDX = 5,
    IMG_FORMAT_QCOW2 = 6
} img_format_kind;

#endif
