#include "io.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(_WIN32)
#include <sys/types.h>
#include <unistd.h>
#else
#include <Windows.h>
#include <io.h>
intptr_t _get_osfhandle(int fd);
#endif

typedef struct mkfs_backend_stdio_file_context {
    FILE* stream;
} mkfs_backend_stdio_file_context;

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

static mkfs_status stdio_file_read_at(mkfs_backend_io* io, uint64_t offset, void* data, size_t length) {
    mkfs_backend_stdio_file_context* context;

    if ((io == NULL) || (io->context == NULL) || (data == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    context = (mkfs_backend_stdio_file_context*)io->context;
    if (seek_file(context->stream, offset) != 0) {
        return MKFS_STATUS_IO_ERROR;
    }
    if (fread(data, 1U, length, context->stream) != length) {
        return MKFS_STATUS_IO_ERROR;
    }
    return MKFS_STATUS_OK;
}

static mkfs_status stdio_file_write_at(mkfs_backend_io* io, uint64_t offset, const void* data, size_t length) {
    mkfs_backend_stdio_file_context* context;

    if ((io == NULL) || (io->context == NULL) || (data == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    context = (mkfs_backend_stdio_file_context*)io->context;
    if (seek_file(context->stream, offset) != 0) {
        return MKFS_STATUS_IO_ERROR;
    }
    if (fwrite(data, 1U, length, context->stream) != length) {
        return MKFS_STATUS_IO_ERROR;
    }
    return MKFS_STATUS_OK;
}

static mkfs_status stdio_file_fill_range(mkfs_backend_io* io, uint64_t offset, uint64_t length, uint8_t value) {
    uint8_t buffer[65536];
    mkfs_status status;

    memset(buffer, (int)value, sizeof(buffer));
    while (length > 0U) {
        size_t chunk = (length > (uint64_t)sizeof(buffer)) ? sizeof(buffer) : (size_t)length;
        status = stdio_file_write_at(io, offset, buffer, chunk);
        if (status != MKFS_STATUS_OK) {
            return status;
        }
        offset += (uint64_t)chunk;
        length -= (uint64_t)chunk;
    }
    return MKFS_STATUS_OK;
}

static mkfs_status stdio_file_grow(mkfs_backend_io* io, uint64_t size_bytes) {
    mkfs_backend_stdio_file_context* context;

    if ((io == NULL) || (io->context == NULL) || (size_bytes == 0U) || (size_bytes < io->size_bytes)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    if (size_bytes == io->size_bytes) {
        return MKFS_STATUS_OK;
    }

    context = (mkfs_backend_stdio_file_context*)io->context;
    if (grow_file_quick(context->stream, size_bytes) != MKFS_STATUS_OK) {
        return MKFS_STATUS_IO_ERROR;
    }
    io->size_bytes = size_bytes;
    return MKFS_STATUS_OK;
}

static mkfs_status stdio_file_shrink(mkfs_backend_io* io, uint64_t size_bytes) {
    mkfs_backend_stdio_file_context* context;

    if ((io == NULL) || (io->context == NULL) || (size_bytes == 0U) || (size_bytes > io->size_bytes)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    if (size_bytes == io->size_bytes) {
        return MKFS_STATUS_OK;
    }

    context = (mkfs_backend_stdio_file_context*)io->context;
#if defined(_WIN32)
    {
        HANDLE handle = (HANDLE)_get_osfhandle(_fileno(context->stream));
        LARGE_INTEGER position;

        if (handle == INVALID_HANDLE_VALUE) {
            return MKFS_STATUS_IO_ERROR;
        }
        position.QuadPart = (__int64)size_bytes;
        if (!SetFilePointerEx(handle, position, NULL, FILE_BEGIN)) {
            return MKFS_STATUS_IO_ERROR;
        }
        if (!SetEndOfFile(handle)) {
            return MKFS_STATUS_IO_ERROR;
        }
    }
#else
    if (ftruncate(fileno(context->stream), (off_t)size_bytes) != 0) {
        return MKFS_STATUS_IO_ERROR;
    }
#endif
    io->size_bytes = size_bytes;
    return MKFS_STATUS_OK;
}

static mkfs_status stdio_file_flush(mkfs_backend_io* io) {
    mkfs_backend_stdio_file_context* context;

    if ((io == NULL) || (io->context == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    context = (mkfs_backend_stdio_file_context*)io->context;
    return (fflush(context->stream) == 0) ? MKFS_STATUS_OK : MKFS_STATUS_IO_ERROR;
}

static void stdio_file_close(mkfs_backend_io* io) {
    mkfs_backend_stdio_file_context* context;

    if ((io == NULL) || (io->context == NULL)) {
        if (io != NULL) {
            memset(io, 0, sizeof(*io));
        }
        return;
    }

    context = (mkfs_backend_stdio_file_context*)io->context;
    fclose(context->stream);
    free(context);
    memset(io, 0, sizeof(*io));
}

mkfs_status mkfs_backend_stdio_file_open(const mkfs_backend_io_options* options, mkfs_backend_io* io) {
    mkfs_backend_stdio_file_context* context;
    mkfs_status status;
    int exists;

    if ((options == NULL) || (options->path == NULL) || (io == NULL) || (options->sector_size == 0U)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    memset(io, 0, sizeof(*io));
    exists = file_exists(options->path);

    context = (mkfs_backend_stdio_file_context*)calloc(1U, sizeof(*context));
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
    io->read_at = stdio_file_read_at;
    io->write_at = stdio_file_write_at;
    io->fill_range = stdio_file_fill_range;
    io->grow = stdio_file_grow;
    io->shrink = stdio_file_shrink;
    io->flush = stdio_file_flush;
    io->close = stdio_file_close;
    return MKFS_STATUS_OK;
}
