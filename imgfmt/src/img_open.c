#include <img/img_open.h>

#include <imgfmt/imgfmt_vdi.h>

#include "raw/imgfmt_raw_open.h"
#include "vdi/imgfmt_vdi_open.h"

#include <string.h>

#define IMGFMT_VDI_PRE_HEADER_SIZE 72U
#define IMGFMT_VDI_SIGNATURE_OFFSET 64U
#define IMGFMT_VDI_SIGNATURE 0xBEDA107FU

static int img_file_open_has_flag(uint32_t open_flags, uint32_t flag) {
    return (open_flags & flag) != 0U;
}

static int img_file_open_supports_format(img_format_kind format) {
    return (format == IMG_FORMAT_AUTO) ||
           (format == IMG_FORMAT_RAW) ||
           (format == IMG_FORMAT_VDI);
}

static uint32_t img_file_open_read_le32(const unsigned char* data) {
    return ((uint32_t)data[0]) |
           ((uint32_t)data[1] << 8U) |
           ((uint32_t)data[2] << 16U) |
           ((uint32_t)data[3] << 24U);
}

static img_status img_file_open_detect_format(img_io* host_io, img_format_kind* resolved_format) {
    static const char vdi_pre_header_prefix[] = "<<< Oracle VirtualBox Disk Image >>>\n";
    unsigned char pre_header[IMGFMT_VDI_PRE_HEADER_SIZE];
    img_status status;

    if ((host_io == NULL) || (resolved_format == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    if (host_io->size_bytes >= IMGFMT_VDI_PRE_HEADER_SIZE) {
        status = img_io_read_at(host_io, 0U, pre_header, sizeof(pre_header));
        if (status != IMG_STATUS_OK) {
            return status;
        }
        if ((memcmp(pre_header, vdi_pre_header_prefix, sizeof(vdi_pre_header_prefix) - 1U) == 0) &&
            (img_file_open_read_le32(pre_header + IMGFMT_VDI_SIGNATURE_OFFSET) == IMGFMT_VDI_SIGNATURE)) {
            *resolved_format = IMG_FORMAT_VDI;
            return IMG_STATUS_OK;
        }
    }

    *resolved_format = IMG_FORMAT_RAW;
    return IMG_STATUS_OK;
}

static img_status img_file_open_raw(
    img_io* host_io,
    const img_file_open_options* options,
    img_file* out_file) {
    img_status status;

    if ((host_io == NULL) || (options == NULL) || (out_file == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((options->format_options != NULL) || (options->format_options_size != 0U)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    if ((host_io->size_bytes == 0U) &&
        img_file_open_has_flag(options->open_flags, IMG_OPEN_FLAG_CREATE_IF_EMPTY) &&
        (options->create_disk_size_bytes != 0U)) {
        if (host_io->resize == NULL) {
            return IMG_STATUS_INVALID_ARGUMENT;
        }
        status = img_io_resize(host_io, options->create_disk_size_bytes);
        if (status != IMG_STATUS_OK) {
            return status;
        }
    }

    return imgfmt_raw_open(host_io, out_file);
}

static img_status img_file_open_build_vdi_options(
    const img_file_open_options* options,
    imgfmt_vdi_file_options* vdi_options) {
    if ((options == NULL) || (vdi_options == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    memset(vdi_options, 0, sizeof(*vdi_options));
    if (options->format_options != NULL) {
        if (options->format_options_size != sizeof(*vdi_options)) {
            return IMG_STATUS_INVALID_ARGUMENT;
        }
        memcpy(vdi_options, options->format_options, sizeof(*vdi_options));
    } else if (options->format_options_size != 0U) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    if (img_file_open_has_flag(options->open_flags, IMG_OPEN_FLAG_CREATE_IF_EMPTY)) {
        if (options->create_disk_size_bytes != 0U) {
            if (vdi_options->has_create_disk_size &&
                (vdi_options->create_disk_size_bytes != options->create_disk_size_bytes)) {
                return IMG_STATUS_INVALID_ARGUMENT;
            }
            vdi_options->has_create_disk_size = 1;
            vdi_options->create_disk_size_bytes = options->create_disk_size_bytes;
        }
        if ((!vdi_options->has_create_disk_size) || (vdi_options->create_disk_size_bytes == 0U)) {
            return IMG_STATUS_INVALID_ARGUMENT;
        }
    } else {
        vdi_options->has_create_disk_size = 0;
        vdi_options->create_disk_size_bytes = 0U;
    }

    return IMG_STATUS_OK;
}

static img_status img_file_open_vdi(
    img_io* host_io,
    const img_file_open_options* options,
    img_file* out_file,
    uint32_t* applied_safe_repairs) {
    imgfmt_vdi_file_options vdi_options;
    imgfmt_vdi_repair_result repair_result;
    img_status status;

    if ((host_io == NULL) || (options == NULL) || (out_file == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    status = img_file_open_build_vdi_options(options, &vdi_options);
    if (status != IMG_STATUS_OK) {
        return status;
    }

    status = imgfmt_vdi_open_with_options(host_io, &vdi_options, out_file);
    if (status != IMG_STATUS_OK) {
        return status;
    }

    if (img_file_open_has_flag(options->open_flags, IMG_OPEN_FLAG_SAFE_REPAIR)) {
        memset(&repair_result, 0, sizeof(repair_result));
        status = imgfmt_vdi_file_check_and_repair(out_file, IMGFMT_VDI_REPAIR_ALL_SAFE, &repair_result);
        if (status != IMG_STATUS_OK) {
            img_file_close(out_file);
            return status;
        }
        if (applied_safe_repairs != NULL) {
            *applied_safe_repairs = repair_result.applied_flags;
        }
    }

    return IMG_STATUS_OK;
}

img_status img_file_open(
    img_io* host_io,
    const img_file_open_options* options,
    img_file* out_file,
    img_file_open_result* out_result) {
    img_file_open_options default_options;
    img_format_kind resolved_format;
    uint32_t applied_safe_repairs = 0U;
    img_status status;

    if ((host_io == NULL) || (out_file == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    if ((host_io->read_at == NULL) ||
        (host_io->write_at == NULL) ||
        (host_io->fill_range == NULL) ||
        (host_io->flush == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    memset(out_file, 0, sizeof(*out_file));
    if (out_result != NULL) {
        memset(out_result, 0, sizeof(*out_result));
    }

    if (options == NULL) {
        memset(&default_options, 0, sizeof(default_options));
        default_options.format = IMG_FORMAT_AUTO;
        options = &default_options;
    }

    if (!img_file_open_supports_format(options->format)) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if ((options->format == IMG_FORMAT_AUTO) && (options->format_options != NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    resolved_format = options->format;
    if (resolved_format == IMG_FORMAT_AUTO) {
        if ((host_io->size_bytes == 0U) &&
            img_file_open_has_flag(options->open_flags, IMG_OPEN_FLAG_CREATE_IF_EMPTY)) {
            return IMG_STATUS_INVALID_ARGUMENT;
        }
        status = img_file_open_detect_format(host_io, &resolved_format);
        if (status != IMG_STATUS_OK) {
            return status;
        }
    }

    switch (resolved_format) {
        case IMG_FORMAT_RAW:
            status = img_file_open_raw(host_io, options, out_file);
            break;
        case IMG_FORMAT_VDI:
            status = img_file_open_vdi(host_io, options, out_file, &applied_safe_repairs);
            break;
        case IMG_FORMAT_AUTO:
        case IMG_FORMAT_VMDK:
        case IMG_FORMAT_VHD:
        case IMG_FORMAT_VHDX:
        case IMG_FORMAT_QCOW2:
        default:
            status = IMG_STATUS_UNSUPPORTED;
            break;
    }
    if (status != IMG_STATUS_OK) {
        memset(out_file, 0, sizeof(*out_file));
        return status;
    }

    if (out_result != NULL) {
        out_result->resolved_format = resolved_format;
        out_result->applied_safe_repairs = applied_safe_repairs;
    }
    return IMG_STATUS_OK;
}
