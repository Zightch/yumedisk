#include "internal.h"
#include "../common/plugin_byteio.h"

#include "../common/file_ops.h"
#include <img/img_plugin.h>

#include <errno.h>
#include <stdlib.h>
#include <string.h>

typedef struct vmdk_open_creation {
    const char* path;
    uint64_t create_size_bytes;
    uint32_t subformat;
    uint32_t zeroed_grain;
    uint64_t split_size_bytes;
    int has_parent;
    const char* parent_path;
    uint32_t parent_link_type;
    vmdk_disk* parent;
    char parent_hint[VMDK_EXTENT_FILENAME_MAX];
    vmdk_create_plan* plan;
} vmdk_open_creation;

static void free_creation_plan(vmdk_open_creation* creation)
{
    if (creation == NULL) {
        return;
    }
    if (creation->plan != NULL) {
        vmdk_create_plan_free(creation->plan);
        free(creation->plan);
        creation->plan = NULL;
    }
    if (creation->parent != NULL) {
        vmdk_disk_free(creation->parent);
        creation->parent = NULL;
    }
}

static img_status vmdk_creation_prepare_parent(vmdk_open_creation* creation)
{
    vmdk_ancestor child_ancestor;
    int same_identity = 0;
    img_status status;

    if (creation->has_parent == 0) {
        return IMG_STATUS_OK;
    }
    status = vmdk_path_same_identity(
        creation->path,
        creation->parent_path,
        &same_identity);
    if (status != IMG_STATUS_OK) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (same_identity != 0) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    child_ancestor.path = creation->path;
    child_ancestor.previous = NULL;
    status = vmdk_disk_open_existing(
        creation->parent_path,
        1,
        VMDK_METADATA_MODE_NONE,
        1U,
        &child_ancestor,
        &creation->parent,
        NULL);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (creation->create_size_bytes == 0U) {
        creation->create_size_bytes = creation->parent->size_bytes;
    } else if (creation->create_size_bytes != creation->parent->size_bytes) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    status = vmdk_path_relative_from_directory(
        creation->path,
        creation->parent_path,
        creation->parent_hint,
        sizeof(creation->parent_hint));
    if (status != IMG_STATUS_OK) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (creation->parent_link_type == VMDK_PARENT_LINK_VIRTUALBOX) {
        if ((creation->parent->descriptor.ddb.has_uuid_image == 0) ||
            (vmdk_uuid_is_zero(creation->parent->descriptor.ddb.uuid_image) != 0)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        /* VirtualBox-style children are matched by scanning the child's own
         * directory, so the parent must live directly beside the child. */
        if (strchr(creation->parent_hint, '/') != NULL) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
    }
    return IMG_STATUS_OK;
}

static img_status prepare_creation(void* user)
{
    vmdk_open_creation* creation = (vmdk_open_creation*)user;
    img_status status;
    uint32_t index;

    status = vmdk_creation_prepare_parent(creation);
    if (status != IMG_STATUS_OK) {
        free_creation_plan(creation);
        return status;
    }
    creation->plan = (vmdk_create_plan*)calloc(1U, sizeof(*creation->plan));
    if (creation->plan == NULL) {
        free_creation_plan(creation);
        return IMG_STATUS_NO_MEMORY;
    }
    status = vmdk_create_plan_init(
        creation->plan,
        creation->path,
        creation->create_size_bytes,
        creation->subformat,
        creation->zeroed_grain,
        creation->split_size_bytes);
    if (status != IMG_STATUS_OK) {
        free_creation_plan(creation);
        return status;
    }
    if (creation->has_parent != 0) {
        status = vmdk_create_plan_set_parent(
            creation->plan,
            &creation->parent->descriptor,
            creation->parent_link_type,
            creation->parent_hint);
        if (status != IMG_STATUS_OK) {
            free_creation_plan(creation);
            return status;
        }
    }
    if (creation->plan->standalone_descriptor != 0) {
        for (index = 0U; index < creation->plan->extent_count; ++index) {
            FILE* probe = NULL;

            status = mkfs_open_existing(
                creation->plan->extents[index].path,
                1,
                &probe);
            if (status == IMG_STATUS_OK) {
                (void)fclose(probe);
                free_creation_plan(creation);
                return IMG_STATUS_ALREADY_EXISTS;
            }
            if (status != IMG_STATUS_NOT_FOUND) {
                free_creation_plan(creation);
                return status;
            }
        }
    }
    return IMG_STATUS_OK;
}

static void vmdk_restore_main_path(const char* path, int path_existed)
{
    if (path_existed == 0) {
        (void)vmdk_host_remove_file(path);
        return;
    }
    {
        FILE* stream = mkfs_file_open_utf8(path, "r+b");

        if (stream != NULL) {
            (void)mkfs_file_truncate(stream, 0U);
            (void)fflush(stream);
            (void)fclose(stream);
        }
    }
}

static void vmdk_remove_created_extents(
    const vmdk_create_plan* plan,
    uint32_t created_extents)
{
    uint32_t index;

    for (index = 0U; index < created_extents; ++index) {
        (void)vmdk_host_remove_file(plan->extents[index].path);
    }
}

static void vmdk_created_extent_attach(
    vmdk_extent* extent,
    vmdk_create_extent* planned,
    const char* path,
    uint64_t start_sector,
    FILE* stream)
{
    extent->is_sparse = planned->is_sparse;
    extent->start_sector = start_sector;
    extent->size_sectors = planned->size_sectors;
    extent->flat_offset_bytes = 0U;
    memcpy(extent->path, path, strlen(path) + 1U);
    extent->host.stream = stream;
    extent->host.size_bytes = 0U;
    extent->host.read_only = 0;
    if (planned->is_sparse != 0) {
        extent->sparse.header = planned->sparse_header;
        extent->sparse.layout = planned->sparse_layout;
        extent->sparse.gd_entries = planned->gd_entries;
        extent->sparse.rgd_entries = planned->rgd_entries;
        extent->sparse.allocated_grains = 0U;
        extent->sparse.next_grain_sector =
            planned->sparse_header.grain_offset_sectors;
        planned->gd_entries = NULL;
        planned->rgd_entries = NULL;
    }
}

static img_status vmdk_disk_from_created_plan(
    vmdk_create_plan* plan,
    FILE** stream_io,
    vmdk_disk** out_disk,
    uint32_t* out_created_extents)
{
    FILE* main_stream = *stream_io;
    vmdk_disk* disk;
    img_status status;
    uint32_t index;
    uint64_t start_sector = 0U;

    *out_disk = NULL;
    *out_created_extents = 0U;
    disk = (vmdk_disk*)calloc(1U, sizeof(*disk));
    if (disk == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }
    img_plugin_lock_init(&disk->lock);
    disk->magic = VMDK_CONTEXT_MAGIC;
    memcpy(disk->path, plan->main_path, strlen(plan->main_path) + 1U);
    disk->descriptor = plan->descriptor;
    disk->capacity_sectors = plan->capacity_sectors;
    disk->size_bytes = plan->size_bytes;
    disk->read_only = 0;
    disk->descriptor_embedded = (plan->standalone_descriptor == 0) ? 1 : 0;
    if ((plan->standalone_descriptor == 0) && (plan->extent_count > 0U)) {
        disk->descriptor_offset_bytes =
            plan->extents[0].sparse_header.descriptor_offset_sectors *
            (uint64_t)VMDK_SECTOR_SIZE;
        disk->descriptor_size_bytes =
            plan->extents[0].sparse_header.descriptor_size_sectors *
            (uint64_t)VMDK_SECTOR_SIZE;
    }
    disk->extent_count = plan->extent_count;
    disk->extents = (vmdk_extent*)calloc(
        (size_t)plan->extent_count,
        sizeof(vmdk_extent));
    if (disk->extents == NULL) {
        free(disk);
        return IMG_STATUS_NO_MEMORY;
    }

    if (plan->standalone_descriptor == 0) {
        vmdk_extent* extent = &disk->extents[0];
        vmdk_create_extent* planned = &plan->extents[0];

        vmdk_created_extent_attach(
            extent,
            planned,
            plan->main_path,
            0U,
            main_stream);
        *stream_io = NULL;

        status = vmdk_create_write_sparse_initial(
            &extent->host,
            &extent->sparse,
            plan->descriptor_text,
            plan->descriptor_text_length,
            1);
        if (status != IMG_STATUS_OK) {
            vmdk_disk_free(disk);
            return status;
        }
        *out_disk = disk;
        return IMG_STATUS_OK;
    }

    if (fwrite(
            plan->descriptor_text,
            1U,
            plan->descriptor_text_length,
            main_stream) != plan->descriptor_text_length) {
        (void)fclose(main_stream);
        *stream_io = NULL;
        vmdk_disk_free(disk);
        return IMG_STATUS_IO_ERROR;
    }
    if (mkfs_file_sync(main_stream) != 0) {
        (void)fclose(main_stream);
        *stream_io = NULL;
        vmdk_disk_free(disk);
        return IMG_STATUS_IO_ERROR;
    }
    (void)fclose(main_stream);
    *stream_io = NULL;

    for (index = 0U; index < plan->extent_count; ++index) {
        vmdk_extent* extent = &disk->extents[index];
        vmdk_create_extent* planned = &plan->extents[index];
        FILE* extent_stream;

        errno = 0;
        extent_stream = mkfs_file_open_utf8(planned->path, "w+bx");
        if (extent_stream == NULL) {
            status = (errno == EEXIST)
                ? IMG_STATUS_ALREADY_EXISTS
                : IMG_STATUS_IO_ERROR;
            vmdk_disk_free(disk);
            return status;
        }
        *out_created_extents = index + 1U;
        vmdk_created_extent_attach(
            extent,
            planned,
            planned->path,
            start_sector,
            extent_stream);
        if (planned->is_sparse != 0) {
            status = vmdk_create_write_sparse_initial(
                &extent->host,
                &extent->sparse,
                NULL,
                0U,
                0);
        } else {
            uint64_t extent_bytes = 0U;

            if (vmdk_sectors_to_bytes(
                    planned->size_sectors,
                    &extent_bytes) == 0) {
                status = IMG_STATUS_LAYOUT_ERROR;
            } else {
                status = vmdk_create_write_flat_initial(
                    &extent->host,
                    extent_bytes);
            }
        }
        if (status != IMG_STATUS_OK) {
            vmdk_disk_free(disk);
            return status;
        }
        start_sector += planned->size_sectors;
    }
    *out_disk = disk;
    return IMG_STATUS_OK;
}

static img_status vmdk_io_image_state(img_instance* instance, img_image_state* out_state)
{
    (void)instance;
    if (out_state == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    *out_state = IMG_IMAGE_STATE_CLEAN;
    return IMG_STATUS_OK;
}

IMG_DEFINE_BYTEIO(
    vmdk_disk, ctx->magic == VMDK_CONTEXT_MAGIC, 1,
    vmdk_context_read_at, vmdk_context_write_at, vmdk_context_fill_range, vmdk_context_flush)

static void vmdk_bind_io(img_instance* out_instance, vmdk_disk* context)
{
    img_bind_byteio(out_instance, context, context->size_bytes);
    out_instance->resize = vmdk_io_resize;
    out_instance->image_state = vmdk_io_image_state;
    out_instance->close = vmdk_io_close;
}

static img_status vmdk_open_impl(
    const char* path,
    uint32_t open_flags,
    const vmdk_open_options* options,
    img_instance* out_io,
    img_open_result* out_result)
{
    int read_only = (open_flags & IMG_OPEN_FLAG_READ_ONLY) != 0U;
    int safe_repair = (open_flags & IMG_OPEN_FLAG_SAFE_REPAIR) != 0U;
    int path_existed = 1;
    vmdk_open_creation creation;
    vmdk_disk* context = NULL;
    FILE* stream = NULL;
    uint64_t size_bytes = 0U;
    int create_new = 0;
    img_status status;

    {
        FILE* probe = NULL;
        img_status probe_status = mkfs_open_existing(path, 1, &probe);

        if (probe_status == IMG_STATUS_OK) {
            (void)fclose(probe);
            path_existed = 1;
        } else if (probe_status == IMG_STATUS_NOT_FOUND) {
            path_existed = 0;
        } else {
            /* Unknown state: never remove a path that may have pre-existed. */
            path_existed = 1;
        }
    }

    memset(&creation, 0, sizeof(creation));
    creation.path = path;
    creation.create_size_bytes =
        (options != NULL) ? options->create_size_bytes : 0U;
    creation.subformat = (options != NULL)
        ? options->subformat
        : VMDK_SUBFORMAT_MONOLITHIC_SPARSE;
    creation.zeroed_grain =
        (options != NULL) ? options->zeroed_grain : 0U;
    creation.split_size_bytes =
        (options != NULL) ? options->split_size_bytes : 0U;
    creation.parent_path = (options != NULL) ? options->create_parent_path : NULL;
    creation.has_parent =
        (creation.parent_path != NULL) && (creation.parent_path[0] != '\0');
    creation.parent_link_type = (options != NULL)
        ? options->create_parent_link_type
        : VMDK_PARENT_LINK_QEMU_VMWARE;
    status = mkfs_open_image(
        path,
        open_flags,
        prepare_creation,
        &creation,
        &stream,
        &size_bytes,
        &create_new);
    if (status != IMG_STATUS_OK) {
        free_creation_plan(&creation);
        return status;
    }

    if (create_new != 0) {
        uint32_t created_extents = 0U;

        if (creation.plan == NULL) {
            free_creation_plan(&creation);
            if (stream != NULL) {
                (void)fclose(stream);
            }
            vmdk_restore_main_path(path, path_existed);
            return IMG_STATUS_IO_ERROR;
        }
        status = vmdk_disk_from_created_plan(
            creation.plan,
            &stream,
            &context,
            &created_extents);
        if (status != IMG_STATUS_OK) {
            if (stream != NULL) {
                (void)fclose(stream);
            }
            if (created_extents > 0U) {
                vmdk_remove_created_extents(creation.plan, created_extents);
            }
            vmdk_restore_main_path(path, path_existed);
            free_creation_plan(&creation);
            return status;
        }
        if (creation.parent != NULL) {
            context->parent = creation.parent;
            creation.parent = NULL;
        }
        free_creation_plan(&creation);
        stream = NULL;
    } else {
        int repair_needed = 0;
        uint32_t metadata_mode =
            (safe_repair && (read_only == 0))
            ? (uint32_t)VMDK_METADATA_MODE_SAFE_REPAIR
            : (uint32_t)VMDK_METADATA_MODE_CHECK;

        free_creation_plan(&creation);
        status = vmdk_disk_open_stream(
            path,
            stream,
            size_bytes,
            read_only,
            metadata_mode,
            0U,
            NULL,
            &context,
            &repair_needed);
        stream = NULL;
        if (status != IMG_STATUS_OK) {
            if ((metadata_mode == (uint32_t)VMDK_METADATA_MODE_CHECK) &&
                (repair_needed != 0)) {
                if (out_result != NULL) {
                    out_result->image_state = IMG_IMAGE_STATE_REPAIRABLE;
                }
                return (safe_repair && (read_only != 0))
                    ? IMG_STATUS_UNSUPPORTED
                    : IMG_STATUS_LAYOUT_ERROR;
            }
            if ((out_result != NULL) && (status == IMG_STATUS_LAYOUT_ERROR)) {
                out_result->image_state = IMG_IMAGE_STATE_UNREPAIRABLE;
            }
            return status;
        }
    }

    vmdk_bind_io(out_io, context);
    if (out_result != NULL) {
        out_result->image_state = IMG_IMAGE_STATE_CLEAN;
    }
    return IMG_STATUS_OK;
}

static img_status vmdk_open_with_options_result(
    const char* path,
    uint32_t open_flags,
    const vmdk_open_options* options,
    img_instance* out_io,
    img_open_result* out_result)
{
    uint32_t subformat = VMDK_SUBFORMAT_MONOLITHIC_SPARSE;
    uint32_t sector_size = 0U;
    uint32_t zeroed_grain = 0U;
    uint64_t split_size_bytes = 0U;
    const char* parent_path = NULL;
    uint32_t parent_link_type = VMDK_PARENT_LINK_QEMU_VMWARE;
    int has_parent = 0;

    if (out_result != NULL) {
        out_result->image_state = IMG_IMAGE_STATE_UNKNOWN;
    }
    if ((path == NULL) || (path[0] == '\0') || (out_io == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    memset(out_io, 0, sizeof(*out_io));
    if (options != NULL) {
        subformat = options->subformat;
        sector_size = options->sector_size;
        zeroed_grain = options->zeroed_grain;
        split_size_bytes = options->split_size_bytes;
        parent_path = options->create_parent_path;
        parent_link_type = options->create_parent_link_type;
        has_parent = (parent_path != NULL) && (parent_path[0] != '\0');
    }
    if ((sector_size != 0U) && (sector_size != VMDK_SECTOR_SIZE)) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if ((subformat != VMDK_SUBFORMAT_MONOLITHIC_SPARSE) &&
        (subformat != VMDK_SUBFORMAT_MONOLITHIC_FLAT) &&
        (subformat != VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_SPARSE) &&
        (subformat != VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_FLAT)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (zeroed_grain > 1U) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((zeroed_grain != 0U) &&
        ((subformat == VMDK_SUBFORMAT_MONOLITHIC_FLAT) ||
         (subformat == VMDK_SUBFORMAT_TWO_GB_MAX_EXTENT_FLAT))) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((split_size_bytes != 0U) &&
        ((split_size_bytes % (uint64_t)VMDK_SECTOR_SIZE) != 0U)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (has_parent != 0) {
        if ((parent_link_type != VMDK_PARENT_LINK_QEMU_VMWARE) &&
            (parent_link_type != VMDK_PARENT_LINK_VIRTUALBOX)) {
            return IMG_STATUS_INVALID_ARGUMENT;
        }
        if (subformat != VMDK_SUBFORMAT_MONOLITHIC_SPARSE) {
            return IMG_STATUS_UNSUPPORTED;
        }
    }
    return vmdk_open_impl(path, open_flags, options, out_io, out_result);
}

img_status vmdk_open_with_options(
    const char* path,
    uint32_t open_flags,
    const vmdk_open_options* options,
    img_instance* out_io)
{
    img_open_result result;

    result.struct_size = (uint32_t)sizeof(result);
    result.image_state = IMG_IMAGE_STATE_UNKNOWN;
    return vmdk_open_with_options_result(
        path,
        open_flags,
        options,
        out_io,
        &result);
}

static img_status vmdk_plugin_open(
    const img_open_request* request,
    img_instance* out_io,
    img_open_result* out_result)
{
    vmdk_open_options options;

    if ((out_result == NULL) || (out_result->struct_size != (uint32_t)sizeof(*out_result))) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    out_result->image_state = IMG_IMAGE_STATE_UNKNOWN;
    if ((request == NULL) || (out_io == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    memset(&options, 0, sizeof(options));
    options.subformat = VMDK_SUBFORMAT_MONOLITHIC_SPARSE;
    options.sector_size = request->sector_size;
    options.create_size_bytes = request->create_size_bytes;
    options.split_size_bytes = 0U;
    return vmdk_open_with_options_result(
        request->path,
        request->open_flags,
        &options,
        out_io,
        out_result);
}

static const char* const VMDK_EXTENSIONS[] = { ".vmdk" };

static const img_plugin_desc VMDK_PLUGIN_DESC = {
    IMG_PLUGIN_ABI_VERSION,
    (uint32_t)sizeof(img_plugin_desc),
    VMDK_EXTENSIONS,
    1U,
    0U,
    vmdk_plugin_open
};

IMG_PLUGIN_ENTRY const img_plugin_desc* yumedisk_img_plugin_entry(void)
{
    return &VMDK_PLUGIN_DESC;
}
