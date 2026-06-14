#include "io.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#if !defined(_WIN32)
#include <sys/types.h>
#endif

static int seek_file(FILE* stream, uint64_t offset) {
#if defined(_WIN32)
    return _fseeki64(stream, (__int64)offset, SEEK_SET);
#else
    return fseeko(stream, (off_t)offset, SEEK_SET);
#endif
}

static int64_t tell_file(FILE* stream) {
#if defined(_WIN32)
    return _ftelli64(stream);
#else
    return ftello(stream);
#endif
}

static int seek_file_end(FILE* stream) {
#if defined(_WIN32)
    return _fseeki64(stream, 0, SEEK_END);
#else
    return fseeko(stream, 0, SEEK_END);
#endif
}

static mkfs_status query_file_size(FILE* stream, uint64_t* size_bytes) {
    int64_t current;
    int64_t end;

    current = tell_file(stream);
    if (current < 0) {
        return MKFS_STATUS_IO_ERROR;
    }
    if (seek_file(stream, 0U) != 0) {
        return MKFS_STATUS_IO_ERROR;
    }
    if (seek_file_end(stream) != 0) {
        return MKFS_STATUS_IO_ERROR;
    }
    end = tell_file(stream);
    if (end < 0) {
        return MKFS_STATUS_IO_ERROR;
    }
    if (seek_file(stream, (uint64_t)current) != 0) {
        return MKFS_STATUS_IO_ERROR;
    }

    *size_bytes = (uint64_t)end;
    return MKFS_STATUS_OK;
}

static int file_exists(const char* path) {
    FILE* stream = fopen(path, "rb");
    if (stream == NULL) {
        return 0;
    }
    fclose(stream);
    return 1;
}

static mkfs_status grow_file_quick(FILE* stream, uint64_t size_bytes) {
    static const uint8_t zero = 0U;

    if (size_bytes == 0U) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    if (seek_file(stream, size_bytes - 1U) != 0) {
        return MKFS_STATUS_IO_ERROR;
    }
    if (fwrite(&zero, 1U, 1U, stream) != 1U) {
        return MKFS_STATUS_IO_ERROR;
    }
    return MKFS_STATUS_OK;
}

mkfs_status mkfs_file_open(const mkfs_options* options, mkfs_file* file) {
    FILE* stream;
    mkfs_status status;
    uint64_t target_size;
    int exists;

    if ((options == NULL) || (file == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    memset(file, 0, sizeof(*file));
    exists = file_exists(options->path);

    if (options->has_new_size) {
        if (exists) {
            return MKFS_STATUS_ALREADY_EXISTS;
        }
        stream = fopen(options->path, "wb+");
        if (stream == NULL) {
            return MKFS_STATUS_IO_ERROR;
        }
        target_size = options->new_size_mib * 1024ULL * 1024ULL;
        status = grow_file_quick(stream, target_size);
        if (status != MKFS_STATUS_OK) {
            fclose(stream);
            return status;
        }
        if (fflush(stream) != 0) {
            fclose(stream);
            return MKFS_STATUS_IO_ERROR;
        }
        file->stream = stream;
        file->size_bytes = target_size;
        file->created = 1;
    } else {
        if (!exists) {
            return MKFS_STATUS_NOT_FOUND;
        }
        stream = fopen(options->path, "rb+");
        if (stream == NULL) {
            return MKFS_STATUS_IO_ERROR;
        }
        status = query_file_size(stream, &file->size_bytes);
        if (status != MKFS_STATUS_OK) {
            fclose(stream);
            return status;
        }
        file->stream = stream;
        file->created = 0;
    }

    if ((file->size_bytes == 0U) || ((file->size_bytes % (uint64_t)options->sector_size) != 0U)) {
        fclose(file->stream);
        memset(file, 0, sizeof(*file));
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    return MKFS_STATUS_OK;
}

void mkfs_file_close(mkfs_file* file) {
    if ((file != NULL) && (file->stream != NULL)) {
        fclose(file->stream);
        memset(file, 0, sizeof(*file));
    }
}

mkfs_status mkfs_file_write_at(mkfs_file* file, uint64_t offset, const void* data, size_t length) {
    if ((file == NULL) || (file->stream == NULL) || (data == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    if ((offset + (uint64_t)length) > file->size_bytes) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }
    if (seek_file(file->stream, offset) != 0) {
        return MKFS_STATUS_IO_ERROR;
    }
    if (fwrite(data, 1U, length, file->stream) != length) {
        return MKFS_STATUS_IO_ERROR;
    }
    return MKFS_STATUS_OK;
}

mkfs_status mkfs_file_read_at(mkfs_file* file, uint64_t offset, void* data, size_t length) {
    if ((file == NULL) || (file->stream == NULL) || (data == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    if ((offset + (uint64_t)length) > file->size_bytes) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }
    if (seek_file(file->stream, offset) != 0) {
        return MKFS_STATUS_IO_ERROR;
    }
    if (fread(data, 1U, length, file->stream) != length) {
        return MKFS_STATUS_IO_ERROR;
    }
    return MKFS_STATUS_OK;
}

mkfs_status mkfs_file_zero_range(mkfs_file* file, uint64_t offset, uint64_t length) {
    uint8_t buffer[65536];
    mkfs_status status;

    memset(buffer, 0, sizeof(buffer));
    while (length > 0U) {
        size_t chunk = (length > (uint64_t)sizeof(buffer)) ? sizeof(buffer) : (size_t)length;
        status = mkfs_file_write_at(file, offset, buffer, chunk);
        if (status != MKFS_STATUS_OK) {
            return status;
        }
        offset += (uint64_t)chunk;
        length -= (uint64_t)chunk;
    }
    return MKFS_STATUS_OK;
}

mkfs_status mkfs_file_flush(mkfs_file* file) {
    if ((file == NULL) || (file->stream == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    return (fflush(file->stream) == 0) ? MKFS_STATUS_OK : MKFS_STATUS_IO_ERROR;
}
