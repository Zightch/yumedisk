#include "backend.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(_WIN32)
#include <sys/types.h>
#endif

typedef struct mkfs_raw_file_context {
    FILE* stream;
} mkfs_raw_file_context;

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

static mkfs_status raw_file_write_at(mkfs_io* io, uint64_t offset, const void* data, size_t length) {
    mkfs_raw_file_context* context;

    if ((io == NULL) || (io->context == NULL) || (data == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    if ((offset + (uint64_t)length) > io->size_bytes) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    context = (mkfs_raw_file_context*)io->context;
    if (seek_file(context->stream, offset) != 0) {
        return MKFS_STATUS_IO_ERROR;
    }
    if (fwrite(data, 1U, length, context->stream) != length) {
        return MKFS_STATUS_IO_ERROR;
    }
    return MKFS_STATUS_OK;
}

static mkfs_status raw_file_read_at(mkfs_io* io, uint64_t offset, void* data, size_t length) {
    mkfs_raw_file_context* context;

    if ((io == NULL) || (io->context == NULL) || (data == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    if ((offset + (uint64_t)length) > io->size_bytes) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    context = (mkfs_raw_file_context*)io->context;
    if (seek_file(context->stream, offset) != 0) {
        return MKFS_STATUS_IO_ERROR;
    }
    if (fread(data, 1U, length, context->stream) != length) {
        return MKFS_STATUS_IO_ERROR;
    }
    return MKFS_STATUS_OK;
}

static mkfs_status raw_file_byte_range(mkfs_io* io, uint64_t offset, uint64_t length, uint8_t num) {
    uint8_t buffer[65536];
    mkfs_status status;

    memset(buffer, (int)num, sizeof(buffer));
    while (length > 0U) {
        size_t chunk = (length > (uint64_t)sizeof(buffer)) ? sizeof(buffer) : (size_t)length;
        status = raw_file_write_at(io, offset, buffer, chunk);
        if (status != MKFS_STATUS_OK) {
            return status;
        }
        offset += (uint64_t)chunk;
        length -= (uint64_t)chunk;
    }
    return MKFS_STATUS_OK;
}

static mkfs_status raw_file_flush(mkfs_io* io) {
    mkfs_raw_file_context* context;

    if ((io == NULL) || (io->context == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    context = (mkfs_raw_file_context*)io->context;
    return (fflush(context->stream) == 0) ? MKFS_STATUS_OK : MKFS_STATUS_IO_ERROR;
}

static void raw_file_close(mkfs_io* io) {
    mkfs_raw_file_context* context;

    if ((io == NULL) || (io->context == NULL)) {
        if (io != NULL) {
            memset(io, 0, sizeof(*io));
        }
        return;
    }

    context = (mkfs_raw_file_context*)io->context;
    fclose(context->stream);
    free(context);
    memset(io, 0, sizeof(*io));
}

const char* mkfs_status_string(mkfs_status status) {
    switch (status) {
    case MKFS_STATUS_OK:
        return "ok";
    case MKFS_STATUS_USAGE:
        return "usage";
    case MKFS_STATUS_INVALID_ARGUMENT:
        return "invalid-argument";
    case MKFS_STATUS_NOT_FOUND:
        return "not-found";
    case MKFS_STATUS_ALREADY_EXISTS:
        return "already-exists";
    case MKFS_STATUS_IO_ERROR:
        return "io-error";
    case MKFS_STATUS_UNSUPPORTED:
        return "unsupported";
    case MKFS_STATUS_LAYOUT_ERROR:
        return "layout-error";
    case MKFS_STATUS_NO_MEMORY:
        return "no-memory";
    case MKFS_STATUS_NOT_IMPLEMENTED:
        return "not-implemented";
    case MKFS_STATUS_ABORTED:
        return "aborted";
    default:
        return "unknown";
    }
}

mkfs_status mkfs_io_read_at(mkfs_io* io, uint64_t offset, void* data, size_t length) {
    if ((io == NULL) || (io->read_at == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    return io->read_at(io, offset, data, length);
}

mkfs_status mkfs_io_write_at(mkfs_io* io, uint64_t offset, const void* data, size_t length) {
    if ((io == NULL) || (io->write_at == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    return io->write_at(io, offset, data, length);
}

mkfs_status mkfs_io_byte_range(mkfs_io* io, uint64_t offset, uint64_t length, uint8_t num) {
    if ((io == NULL) || (io->byte_range == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    return io->byte_range(io, offset, length, num);
}

mkfs_status mkfs_io_flush(mkfs_io* io) {
    if ((io == NULL) || (io->flush == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    return io->flush(io);
}

void mkfs_io_close(mkfs_io* io) {
    if (io == NULL) {
        return;
    }
    if (io->close != NULL) {
        io->close(io);
        return;
    }
    memset(io, 0, sizeof(*io));
}

mkfs_status mkfs_raw_file_open(const mkfs_raw_file_options* options, mkfs_io* io) {
    mkfs_raw_file_context* context;
    mkfs_status status;
    int exists;

    if ((options == NULL) || (options->path == NULL) || (io == NULL) || (options->sector_size == 0U)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    memset(io, 0, sizeof(*io));
    exists = file_exists(options->path);

    context = (mkfs_raw_file_context*)calloc(1U, sizeof(*context));
    if (context == NULL) {
        return MKFS_STATUS_NO_MEMORY;
    }

    if (options->has_create_size) {
        if (exists) {
            free(context);
            return MKFS_STATUS_ALREADY_EXISTS;
        }
        if (options->create_size_bytes == 0U) {
            free(context);
            return MKFS_STATUS_INVALID_ARGUMENT;
        }
        context->stream = fopen(options->path, "wb+");
        if (context->stream == NULL) {
            free(context);
            return MKFS_STATUS_IO_ERROR;
        }
        status = grow_file_quick(context->stream, options->create_size_bytes);
        if (status != MKFS_STATUS_OK) {
            fclose(context->stream);
            free(context);
            return status;
        }
        if (fflush(context->stream) != 0) {
            fclose(context->stream);
            free(context);
            return MKFS_STATUS_IO_ERROR;
        }
        io->size_bytes = options->create_size_bytes;
    } else {
        if (!exists) {
            free(context);
            return MKFS_STATUS_NOT_FOUND;
        }
        context->stream = fopen(options->path, "rb+");
        if (context->stream == NULL) {
            free(context);
            return MKFS_STATUS_IO_ERROR;
        }
        status = query_file_size(context->stream, &io->size_bytes);
        if (status != MKFS_STATUS_OK) {
            fclose(context->stream);
            free(context);
            return status;
        }
    }

    if ((io->size_bytes == 0U) || ((io->size_bytes % (uint64_t)options->sector_size) != 0U)) {
        fclose(context->stream);
        free(context);
        memset(io, 0, sizeof(*io));
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    io->context = context;
    io->read_at = raw_file_read_at;
    io->write_at = raw_file_write_at;
    io->byte_range = raw_file_byte_range;
    io->flush = raw_file_flush;
    io->close = raw_file_close;
    return MKFS_STATUS_OK;
}
