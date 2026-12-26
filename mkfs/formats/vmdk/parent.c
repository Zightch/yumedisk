#include "internal.h"

#include "../common/file_ops.h"

#include <stdlib.h>
#include <string.h>

typedef struct vmdk_parent_scan {
    const unsigned char* parent_uuid;
    const unsigned char* parent_modification_uuid;
    int require_modification;
    uint32_t image_matches;
    uint32_t modification_matches;
    int too_many;
    img_status stop_error;
    char* match_path;
} vmdk_parent_scan;

static img_status vmdk_parent_read_candidate(
    const char* path,
    vmdk_descriptor* descriptor)
{
    FILE* stream = NULL;
    uint64_t size_bytes = 0U;
    img_status status;

    status = mkfs_open_existing(path, 1, &stream);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (mkfs_file_size(stream, &size_bytes) != 0) {
        (void)fclose(stream);
        return IMG_STATUS_IO_ERROR;
    }
    if (size_bytes == 0U) {
        (void)fclose(stream);
        return IMG_STATUS_LAYOUT_ERROR;
    }
    {
        unsigned char prefix[4];
        size_t prefix_length = (size_bytes < 4U) ? (size_t)size_bytes : 4U;

        if (fread(prefix, 1U, prefix_length, stream) != prefix_length) {
            (void)fclose(stream);
            return IMG_STATUS_IO_ERROR;
        }
        if ((prefix_length == 4U) && (memcmp(prefix, "KDMV", 4U) == 0)) {
            unsigned char header_raw[VMDK_HEADER_SIZE];
            vmdk_sparse_header header;
            uint64_t host_sectors;
            uint64_t descriptor_bytes;
            unsigned char* text;
            size_t offset;

            if ((size_bytes < (uint64_t)VMDK_HEADER_SIZE) ||
                ((size_bytes % (uint64_t)VMDK_SECTOR_SIZE) != 0U) ||
                (mkfs_file_seek(stream, 0U, SEEK_SET) != 0) ||
                (fread(header_raw, 1U, sizeof(header_raw), stream) !=
                 sizeof(header_raw))) {
                (void)fclose(stream);
                return IMG_STATUS_IO_ERROR;
            }
            vmdk_sparse_decode_header(header_raw, &header);
            if ((header.magic != VMDK_SPARSE_MAGIC) ||
                (header.descriptor_offset_sectors < 1U) ||
                (header.descriptor_size_sectors == 0U) ||
                (header.descriptor_size_sectors >
                 (VMDK_DESCRIPTOR_MAX_BYTES / (uint64_t)VMDK_SECTOR_SIZE))) {
                (void)fclose(stream);
                return IMG_STATUS_LAYOUT_ERROR;
            }
            host_sectors = size_bytes / (uint64_t)VMDK_SECTOR_SIZE;
            if ((header.descriptor_offset_sectors > host_sectors) ||
                (header.descriptor_size_sectors >
                 (host_sectors - header.descriptor_offset_sectors))) {
                (void)fclose(stream);
                return IMG_STATUS_LAYOUT_ERROR;
            }
            descriptor_bytes =
                header.descriptor_size_sectors * (uint64_t)VMDK_SECTOR_SIZE;
            if (descriptor_bytes > (uint64_t)SIZE_MAX) {
                (void)fclose(stream);
                return IMG_STATUS_NO_MEMORY;
            }
            text = (unsigned char*)malloc((size_t)descriptor_bytes);
            if (text == NULL) {
                (void)fclose(stream);
                return IMG_STATUS_NO_MEMORY;
            }
            if ((mkfs_file_seek(
                     stream,
                     header.descriptor_offset_sectors *
                         (uint64_t)VMDK_SECTOR_SIZE,
                     SEEK_SET) != 0) ||
                (fread(text, 1U, (size_t)descriptor_bytes, stream) !=
                 (size_t)descriptor_bytes)) {
                free(text);
                (void)fclose(stream);
                return IMG_STATUS_IO_ERROR;
            }
            offset = 0U;
            while ((offset < (size_t)descriptor_bytes) &&
                   (text[offset] != 0U)) {
                offset += 1U;
            }
            if (offset == 0U) {
                free(text);
                (void)fclose(stream);
                return IMG_STATUS_LAYOUT_ERROR;
            }
            status = vmdk_descriptor_parse(
                (const char*)text,
                offset,
                descriptor);
            free(text);
            (void)fclose(stream);
            return status;
        }
    }
    {
        unsigned char* text;
        size_t length = (size_t)size_bytes;

        if (size_bytes > VMDK_DESCRIPTOR_MAX_BYTES) {
            (void)fclose(stream);
            return IMG_STATUS_LAYOUT_ERROR;
        }
        if (mkfs_file_seek(stream, 0U, SEEK_SET) != 0) {
            (void)fclose(stream);
            return IMG_STATUS_IO_ERROR;
        }
        text = (unsigned char*)malloc(length);
        if (text == NULL) {
            (void)fclose(stream);
            return IMG_STATUS_NO_MEMORY;
        }
        if (fread(text, 1U, length, stream) != length) {
            free(text);
            (void)fclose(stream);
            return IMG_STATUS_IO_ERROR;
        }
        (void)fclose(stream);
        status = vmdk_descriptor_parse(
            (const char*)text,
            length,
            descriptor);
        free(text);
        return status;
    }
}

static img_status vmdk_parent_directory(
    const char* path,
    char* out,
    size_t out_capacity)
{
    size_t directory_length = 0U;
    size_t index;

    if ((path == NULL) || (out == NULL) || (out_capacity == 0U)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    for (index = 0U; path[index] != '\0'; ++index) {
        if ((path[index] == '/') || (path[index] == '\\')) {
            directory_length = index + 1U;
        }
    }
    if (directory_length == 0U) {
        if (out_capacity < 2U) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        out[0] = '.';
        out[1] = '\0';
        return IMG_STATUS_OK;
    }
    if (directory_length >= out_capacity) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    memcpy(out, path, directory_length);
    out[directory_length] = '\0';
    return IMG_STATUS_OK;
}

static int vmdk_parent_scan_callback(const char* path, void* user)
{
    vmdk_parent_scan* scan = (vmdk_parent_scan*)user;
    vmdk_descriptor candidate;
    img_status status;

    status = vmdk_parent_read_candidate(path, &candidate);
    if (status == IMG_STATUS_NO_MEMORY) {
        scan->stop_error = IMG_STATUS_NO_MEMORY;
        return 1;
    }
    if (status != IMG_STATUS_OK) {
        return 0;
    }
    if ((candidate.ddb.has_uuid_image == 0) ||
        (memcmp(candidate.ddb.uuid_image, scan->parent_uuid, 16U) != 0)) {
        return 0;
    }
    scan->image_matches += 1U;
    if (scan->require_modification != 0) {
        if ((candidate.ddb.has_uuid_modification == 0) ||
            (memcmp(
                 candidate.ddb.uuid_modification,
                 scan->parent_modification_uuid,
                 16U) != 0)) {
            return 0;
        }
        scan->modification_matches += 1U;
        if (scan->modification_matches > 1U) {
            scan->too_many = 1;
            return 1;
        }
    } else if (scan->image_matches > 1U) {
        scan->too_many = 1;
        return 1;
    }
    if (scan->match_path == NULL) {
        size_t length = strlen(path);
        char* copy = (char*)malloc(length + 1U);

        if (copy == NULL) {
            scan->stop_error = IMG_STATUS_NO_MEMORY;
            return 1;
        }
        memcpy(copy, path, length + 1U);
        scan->match_path = copy;
    }
    return 0;
}

static img_status vmdk_parent_scan_same_directory(
    const char* child_path,
    const vmdk_descriptor* child_descriptor,
    char* out_path,
    size_t out_capacity)
{
    vmdk_parent_scan scan;
    char directory[VMDK_PATH_MAX];
    int list_result;
    img_status status;

    status = vmdk_parent_directory(child_path, directory, sizeof(directory));
    if (status != IMG_STATUS_OK) {
        return status;
    }
    memset(&scan, 0, sizeof(scan));
    scan.parent_uuid = child_descriptor->ddb.uuid_parent;
    scan.parent_modification_uuid =
        child_descriptor->ddb.uuid_parentmodification;
    scan.require_modification =
        (child_descriptor->ddb.has_uuid_parentmodification != 0) &&
        (vmdk_uuid_is_zero(child_descriptor->ddb.uuid_parentmodification) == 0);
    scan.stop_error = IMG_STATUS_OK;

    list_result = mkfs_file_list_directory(
        directory,
        ".vmdk",
        vmdk_parent_scan_callback,
        &scan);
    if (scan.stop_error != IMG_STATUS_OK) {
        free(scan.match_path);
        return scan.stop_error;
    }
    if (list_result < 0) {
        free(scan.match_path);
        return IMG_STATUS_IO_ERROR;
    }
    if (scan.too_many != 0) {
        free(scan.match_path);
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (scan.image_matches == 0U) {
        free(scan.match_path);
        return IMG_STATUS_NOT_FOUND;
    }
    if ((scan.require_modification != 0) &&
        (scan.modification_matches == 0U)) {
        free(scan.match_path);
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (scan.match_path == NULL) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (strlen(scan.match_path) >= out_capacity) {
        free(scan.match_path);
        return IMG_STATUS_LAYOUT_ERROR;
    }
    memcpy(out_path, scan.match_path, strlen(scan.match_path) + 1U);
    free(scan.match_path);
    return IMG_STATUS_OK;
}

static img_status vmdk_parent_path_equals(
    const char* left,
    const char* right,
    int* equal_out)
{
    char left_normalized[VMDK_PATH_MAX];
    char right_normalized[VMDK_PATH_MAX];
    img_status status;

    status = vmdk_path_normalize_identity(
        left,
        left_normalized,
        sizeof(left_normalized));
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = vmdk_path_normalize_identity(
        right,
        right_normalized,
        sizeof(right_normalized));
    if (status != IMG_STATUS_OK) {
        return status;
    }
    *equal_out = vmdk_path_names_equal(left_normalized, right_normalized);
    return IMG_STATUS_OK;
}

static img_status vmdk_parent_matches_ancestor(
    const char* path,
    const char* current_path,
    const vmdk_ancestor* ancestors,
    int* matches_out)
{
    const vmdk_ancestor* cursor;
    int equal = 0;
    img_status status;

    *matches_out = 0;
    status = vmdk_parent_path_equals(path, current_path, &equal);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (equal != 0) {
        *matches_out = 1;
        return IMG_STATUS_OK;
    }
    for (cursor = ancestors; cursor != NULL; cursor = cursor->previous) {
        status = vmdk_parent_path_equals(path, cursor->path, &equal);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        if (equal != 0) {
            *matches_out = 1;
            return IMG_STATUS_OK;
        }
    }
    return IMG_STATUS_OK;
}

img_status vmdk_disk_resolve_parent(
    vmdk_disk* disk,
    const vmdk_ancestor* ancestors)
{
    const vmdk_descriptor* descriptor;
    char parent_path[VMDK_PATH_MAX];
    int has_hint;
    int has_parent_cid;
    int has_uuid_parent;
    int has_parent_modification;
    int matches = 0;
    vmdk_ancestor current;
    vmdk_disk* parent = NULL;
    img_status status;

    if (disk == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    descriptor = &disk->descriptor;
    if (descriptor->has_change_track_path != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    has_hint = (descriptor->has_parent_file_hint != 0) &&
               (descriptor->parent_file_name_hint[0] != '\0');
    has_parent_cid = descriptor->parent_cid != VMDK_CID_NO_PARENT;
    has_uuid_parent = (descriptor->ddb.has_uuid_parent != 0) &&
                      (vmdk_uuid_is_zero(descriptor->ddb.uuid_parent) == 0);
    has_parent_modification =
        (descriptor->ddb.has_uuid_parentmodification != 0) &&
        (vmdk_uuid_is_zero(descriptor->ddb.uuid_parentmodification) == 0);
    if ((has_hint == 0) && (has_parent_cid == 0) && (has_uuid_parent == 0)) {
        return IMG_STATUS_OK;
    }
    if ((disk->chain_depth + 1U) >= VMDK_PARENT_MAX_DEPTH) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    if (has_hint != 0) {
        status = vmdk_path_resolve_relative(
            disk->path,
            descriptor->parent_file_name_hint,
            parent_path,
            sizeof(parent_path));
        if (status != IMG_STATUS_OK) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
    } else if (has_uuid_parent != 0) {
        status = vmdk_parent_scan_same_directory(
            disk->path,
            descriptor,
            parent_path,
            sizeof(parent_path));
        if (status != IMG_STATUS_OK) {
            return status;
        }
    } else {
        /* A child CID without a hint or DDB UUID cannot be located. */
        return IMG_STATUS_NOT_FOUND;
    }

    status = vmdk_parent_matches_ancestor(
        parent_path,
        disk->path,
        ancestors,
        &matches);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (matches != 0) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    current.path = disk->path;
    current.previous = ancestors;
    status = vmdk_disk_open_existing(
        parent_path,
        1,
        VMDK_METADATA_MODE_NONE,
        disk->chain_depth + 1U,
        &current,
        &parent);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if ((parent->size_bytes != disk->size_bytes) ||
        (parent->capacity_sectors != disk->capacity_sectors)) {
        vmdk_disk_free(parent);
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (has_parent_cid != 0) {
        if (parent->descriptor.cid != descriptor->parent_cid) {
            vmdk_disk_free(parent);
            return IMG_STATUS_LAYOUT_ERROR;
        }
    }
    if (has_uuid_parent != 0) {
        if ((parent->descriptor.ddb.has_uuid_image == 0) ||
            (memcmp(
                 parent->descriptor.ddb.uuid_image,
                 descriptor->ddb.uuid_parent,
                 16U) != 0)) {
            vmdk_disk_free(parent);
            return IMG_STATUS_LAYOUT_ERROR;
        }
    }
    if (has_parent_modification != 0) {
        if ((parent->descriptor.ddb.has_uuid_modification == 0) ||
            (memcmp(
                 parent->descriptor.ddb.uuid_modification,
                 descriptor->ddb.uuid_parentmodification,
                 16U) != 0)) {
            vmdk_disk_free(parent);
            return IMG_STATUS_LAYOUT_ERROR;
        }
    }
    if ((has_parent_cid == 0) && (has_uuid_parent == 0)) {
        /* A hint alone does not identify the parent content. */
        vmdk_disk_free(parent);
        return IMG_STATUS_LAYOUT_ERROR;
    }
    disk->parent = parent;
    return IMG_STATUS_OK;
}
