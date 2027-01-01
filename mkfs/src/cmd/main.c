#include "cli.h"

#include "../loader/loader.h"

#include <img/img_instance.h>
#include <img/img_plugin.h>
#include <img/img_status.h>
#include <mkfs/format.h>
#include <mkfs/partition.h>

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#define OVERWRITE_PROMPT "是否继续？此操作可能会造成文件原数据损坏或丢失 [y/n]: "
#define REPAIR_PROMPT "检测到镜像可安全修复，是否先修复并继续？[y/n]: "

static const char* format_step_name(mkfs_format_step step) {
    switch (step) {
    case MKFS_FORMAT_STEP_PLAN:
        return "plan";
    case MKFS_FORMAT_STEP_VALIDATE:
        return "validate";
    case MKFS_FORMAT_STEP_OPEN_PARTITION:
        return "open-partition";
    case MKFS_FORMAT_STEP_FORMAT_PARTITION:
        return "format-partition";
    case MKFS_FORMAT_STEP_WRITE_PARTITION_TABLE:
        return "write-partition-table";
    case MKFS_FORMAT_STEP_FLUSH_DISK:
        return "flush-disk";
    case MKFS_FORMAT_STEP_NONE:
    default:
        return "none";
    }
}

static void print_summary(
    const mkfs_options* options,
    const mkfs_partition_layout* layout)
{
    fprintf(
        stdout,
        "formatted path=%s fs=%s partition=%s sector_size=%u align=%u start_lba=%llu sectors=%llu\n",
        options->path,
        mkfs_filesystem_name(options->fs_kind),
        mkfs_partition_kind_name(options->partition_kind),
        options->sector_size,
        options->align_sectors,
        (unsigned long long)layout->partition_first_lba,
        (unsigned long long)layout->partition_sector_count
    );
}

static img_status open_image(
    const mkfs_options* options,
    uint64_t create_disk_size_bytes,
    uint32_t open_flags,
    img_instance* backend_io,
    img_open_result* result,
    char* error,
    size_t error_size) {
    if ((options == NULL) || (backend_io == NULL) || (result == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (error != NULL) {
        error[0] = '\0';
    }
    memset(result, 0, sizeof(*result));
    if (options->format_selection == MKFS_FORMAT_SELECTION_EXPLICIT) {
        return mkfs_open_explicit_format(
            options->format_name,
            options->path,
            open_flags,
            options->sector_size,
            create_disk_size_bytes,
            backend_io,
            result,
            error,
            error_size);
    }
    return mkfs_open_auto_format(
        options->path,
        open_flags,
        options->sector_size,
        create_disk_size_bytes,
        backend_io,
        result,
        error,
        error_size);
}

static img_status confirm_action(const char* prompt) {
    char line[64];

    for (;;) {
        size_t index;

        fputs(prompt, stdout);
        fflush(stdout);

        if (fgets(line, sizeof(line), stdin) == NULL) {
            return IMG_STATUS_ABORTED;
        }

        for (index = 0U; line[index] != '\0'; ++index) {
            unsigned char ch = (unsigned char)line[index];

            if (isspace(ch)) {
                continue;
            }
            if ((ch == 'y') || (ch == 'Y')) {
                return IMG_STATUS_OK;
            }
            if ((ch == 'n') || (ch == 'N')) {
                return IMG_STATUS_ABORTED;
            }
            break;
        }

        fprintf(stderr, "invalid input: please enter y or n\n");
    }
}

static void print_failure(const char* stage, img_status status, const char* error) {
    if ((error != NULL) && (error[0] != '\0')) {
        fprintf(stderr, "%s failed: %s: %s\n", stage, img_status_string(status), error);
    } else {
        fprintf(stderr, "%s failed: %s\n", stage, img_status_string(status));
    }
}

static int cancel_mkfs(img_status status) {
    fprintf(stderr, "mkfs cancelled: %s\n", img_status_string(status));
    return (int)status;
}

static int run_command(const mkfs_options* options) {
    mkfs_format_request format_request;
    mkfs_format_outcome outcome;
    mkfs_status core_status;
    img_instance backend_io;
    img_open_result open_result;
    char error[1024];
    img_status status;

    memset(error, 0, sizeof(error));
    if (options->list_plugins != 0) {
        status = mkfs_list_plugins(stdout, error, sizeof(error));
        if (status != IMG_STATUS_OK) {
            print_failure("list", status, error);
            return (int)status;
        }
        return 0;
    }

    if (options->planned_partition != NULL) {
        const mkfs_partition_layout* layout = mkfs_partition_plan_handle_layout(options->planned_partition);
        status = open_image(
            options,
            layout->disk_size_bytes,
            (uint32_t)IMG_OPEN_FLAG_MUST_CREATE,
            &backend_io,
            &open_result,
            error,
            sizeof(error));
        if (status != IMG_STATUS_OK) {
            print_failure("mkfs", status, error);
            return (int)status;
        }
    } else {
        uint32_t open_flags = (uint32_t)IMG_OPEN_FLAG_OPEN_EXISTING;

        if (options->assume_repair != 0) {
            open_flags |= (uint32_t)IMG_OPEN_FLAG_SAFE_REPAIR;
        }
        status = open_image(
            options,
            0U,
            open_flags,
            &backend_io,
            &open_result,
            error,
            sizeof(error));
        if ((status == IMG_STATUS_LAYOUT_ERROR) &&
            (open_result.image_state == IMG_IMAGE_STATE_REPAIRABLE) &&
            (options->assume_repair == 0)) {
            status = confirm_action(REPAIR_PROMPT);
            if (status != IMG_STATUS_OK) {
                return cancel_mkfs(status);
            }
            status = open_image(
                options,
                0U,
                (uint32_t)(IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR),
                &backend_io,
                &open_result,
                error,
                sizeof(error));
            if (status != IMG_STATUS_OK) {
                print_failure("mkfs", status, error);
                return (int)status;
            }
        } else if (status != IMG_STATUS_OK) {
            print_failure("mkfs", status, error);
            return (int)status;
        }

        if (options->assume_yes == 0) {
            status = confirm_action(OVERWRITE_PROMPT);
            if (status != IMG_STATUS_OK) {
                img_instance_close(&backend_io);
                return cancel_mkfs(status);
            }
        }
    }

    memset(&format_request, 0, sizeof(format_request));
    format_request.filesystem = options->fs_kind;
    format_request.partition_kind = options->partition_kind;
    format_request.sector_size = options->sector_size;
    format_request.align_sectors = options->align_sectors;
    memset(&outcome, 0, sizeof(outcome));
    error[0] = '\0';
    if (options->planned_partition != NULL) {
        core_status = mkfs_format_disk_with_plan(
            &backend_io.io,
            &format_request,
            options->planned_partition,
            &outcome);
    } else {
        core_status = mkfs_format_disk(&backend_io.io, &format_request, &outcome);
    }
    img_instance_close(&backend_io);
    if (core_status != MKFS_STATUS_OK) {
        img_status mapped = mkfs_cli_img_status(core_status);
        fprintf(
            stderr,
            "mkfs failed at %s: %s\n",
            format_step_name(outcome.failed_step),
            img_status_string(mapped));
        return (int)mapped;
    }

    print_summary(options, &outcome.layout);
    return 0;
}

int main(int argc, char** argv) {
    mkfs_options options;
    img_status status = mkfs_parse_options(argc, argv, &options);
    int result;

    if (status == IMG_STATUS_OK) {
        result = run_command(&options);
    } else {
        if (status != IMG_STATUS_USAGE) {
            fprintf(stderr, "argument error: %s\n", img_status_string(status));
        }
        mkfs_print_usage(stderr, (argc > 0) ? argv[0] : "yumedisk-mkfs");
        result = (int)status;
    }
    mkfs_options_clear(&options);
    return result;
}
