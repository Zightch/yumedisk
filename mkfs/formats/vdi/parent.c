#include "internal.h"

#include "../common/file_ops.h"

#include <stdlib.h>
#include <string.h>

typedef struct vdi_parent_scan {
    const unsigned char* linkage;
    const unsigned char* parent_modify;
    int require_modify;
    uint32_t create_matches;
    uint32_t modify_matches;
    int too_many;
    img_status stop_error;
    char* match_path;
} vdi_parent_scan;

int vdi_ancestor_contains_uuid(
    const vdi_ancestor* ancestors,
    const unsigned char* uuid_create)
{
    while (ancestors != NULL) {
        if (memcmp(ancestors->uuid_create, uuid_create, 16U) == 0) {
            return 1;
        }
        ancestors = ancestors->previous;
    }
    return 0;
}

static char* vdi_path_directory(const char* path)
{
    const char* last_separator = NULL;
    size_t length;
    size_t index;
    char* directory;

    for (index = 0U; path[index] != '\0'; ++index) {
        if ((path[index] == '/') || (path[index] == '\\')) {
            last_separator = path + index;
        }
    }
    if (last_separator == NULL) {
        directory = (char*)malloc(2U);
        if (directory == NULL) {
            return NULL;
        }
        directory[0] = '.';
        directory[1] = '\0';
        return directory;
    }
    length = (size_t)(last_separator - path) + 1U;
    directory = (char*)malloc(length + 1U);
    if (directory == NULL) {
        return NULL;
    }
    memcpy(directory, path, length);
    directory[length] = '\0';
    return directory;
}

static int vdi_parent_scan_callback(const char* path, void* user)
{
    vdi_parent_scan* scan = (vdi_parent_scan*)user;
    vdi_header header;
    uint64_t host_size = 0U;
    img_status status;

    status = vdi_read_header_file(path, &header, &host_size);
    if (status == IMG_STATUS_NO_MEMORY) {
        scan->stop_error = IMG_STATUS_NO_MEMORY;
        return 1;
    }
    if (status != IMG_STATUS_OK) {
        return 0;
    }
    if (!vdi_is_supported_image_type(header.image_type)) {
        return 0;
    }
    if (memcmp(header.uuid_create, scan->linkage, 16U) != 0) {
        return 0;
    }

    scan->create_matches += 1U;
    if (scan->require_modify != 0) {
        if (memcmp(header.uuid_modify, scan->parent_modify, 16U) != 0) {
            return 0;
        }
        scan->modify_matches += 1U;
        if (scan->modify_matches > 1U) {
            scan->too_many = 1;
            return 1;
        }
    } else if (scan->create_matches > 1U) {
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

img_status vdi_find_parent_path(
    const char* child_path,
    const vdi_header* child_header,
    char** parent_path_out)
{
    vdi_parent_scan scan;
    char* directory;
    int list_result;

    if ((child_path == NULL) || (child_path[0] == '\0') ||
        (child_header == NULL) || (parent_path_out == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    *parent_path_out = NULL;
    if (vdi_uuid_is_zero(child_header->uuid_linkage)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    memset(&scan, 0, sizeof(scan));
    scan.linkage = child_header->uuid_linkage;
    scan.parent_modify = child_header->uuid_parent_modify;
    scan.require_modify = vdi_uuid_is_zero(child_header->uuid_parent_modify) ? 0 : 1;
    scan.stop_error = IMG_STATUS_OK;

    directory = vdi_path_directory(child_path);
    if (directory == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }
    list_result = mkfs_file_list_directory(
        directory,
        ".vdi",
        vdi_parent_scan_callback,
        &scan);
    free(directory);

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
    if (scan.create_matches == 0U) {
        free(scan.match_path);
        return IMG_STATUS_NOT_FOUND;
    }
    if ((scan.require_modify != 0) && (scan.modify_matches == 0U)) {
        free(scan.match_path);
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (scan.match_path == NULL) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    *parent_path_out = scan.match_path;
    return IMG_STATUS_OK;
}
