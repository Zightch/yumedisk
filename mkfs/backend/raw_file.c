#include "media.h"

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

static mkfs_status raw_file_write_at(mkfs_media* media, uint64_t offset, const void* data, size_t length) {
    mkfs_raw_file_context* context;

    if ((media == NULL) || (media->context == NULL) || (data == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    if ((offset + (uint64_t)length) > media->size_bytes) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    context = (mkfs_raw_file_context*)media->context;
    if (seek_file(context->stream, offset) != 0) {
        return MKFS_STATUS_IO_ERROR;
    }
    if (fwrite(data, 1U, length, context->stream) != length) {
        return MKFS_STATUS_IO_ERROR;
    }
    return MKFS_STATUS_OK;
}

static mkfs_status raw_file_read_at(mkfs_media* media, uint64_t offset, void* data, size_t length) {
    mkfs_raw_file_context* context;

    if ((media == NULL) || (media->context == NULL) || (data == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    if ((offset + (uint64_t)length) > media->size_bytes) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    context = (mkfs_raw_file_context*)media->context;
    if (seek_file(context->stream, offset) != 0) {
        return MKFS_STATUS_IO_ERROR;
    }
    if (fread(data, 1U, length, context->stream) != length) {
        return MKFS_STATUS_IO_ERROR;
    }
    return MKFS_STATUS_OK;
}

static mkfs_status raw_file_zero_range(mkfs_media* media, uint64_t offset, uint64_t length) {
    uint8_t buffer[65536];
    mkfs_status status;

    memset(buffer, 0, sizeof(buffer));
    while (length > 0U) {
        size_t chunk = (length > (uint64_t)sizeof(buffer)) ? sizeof(buffer) : (size_t)length;
        status = raw_file_write_at(media, offset, buffer, chunk);
        if (status != MKFS_STATUS_OK) {
            return status;
        }
        offset += (uint64_t)chunk;
        length -= (uint64_t)chunk;
    }
    return MKFS_STATUS_OK;
}

static mkfs_status raw_file_flush(mkfs_media* media) {
    mkfs_raw_file_context* context;

    if ((media == NULL) || (media->context == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    context = (mkfs_raw_file_context*)media->context;
    return (fflush(context->stream) == 0) ? MKFS_STATUS_OK : MKFS_STATUS_IO_ERROR;
}

static void raw_file_close(mkfs_media* media) {
    mkfs_raw_file_context* context;

    if ((media == NULL) || (media->context == NULL)) {
        if (media != NULL) {
            memset(media, 0, sizeof(*media));
        }
        return;
    }

    context = (mkfs_raw_file_context*)media->context;
    fclose(context->stream);
    free(context);
    memset(media, 0, sizeof(*media));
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

mkfs_status mkfs_media_read_at(mkfs_media* media, uint64_t offset, void* data, size_t length) {
    if ((media == NULL) || (media->read_at == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    return media->read_at(media, offset, data, length);
}

mkfs_status mkfs_media_write_at(mkfs_media* media, uint64_t offset, const void* data, size_t length) {
    if ((media == NULL) || (media->write_at == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    return media->write_at(media, offset, data, length);
}

mkfs_status mkfs_media_zero_range(mkfs_media* media, uint64_t offset, uint64_t length) {
    if ((media == NULL) || (media->zero_range == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    return media->zero_range(media, offset, length);
}

mkfs_status mkfs_media_flush(mkfs_media* media) {
    if ((media == NULL) || (media->flush == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    return media->flush(media);
}

void mkfs_media_close(mkfs_media* media) {
    if (media == NULL) {
        return;
    }
    if (media->close != NULL) {
        media->close(media);
        return;
    }
    memset(media, 0, sizeof(*media));
}

mkfs_status mkfs_raw_file_open(const mkfs_raw_file_options* options, mkfs_media* media) {
    mkfs_raw_file_context* context;
    mkfs_status status;
    int exists;

    if ((options == NULL) || (options->path == NULL) || (media == NULL) || (options->sector_size == 0U)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    memset(media, 0, sizeof(*media));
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
        media->size_bytes = options->create_size_bytes;
        media->created = 1;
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
        status = query_file_size(context->stream, &media->size_bytes);
        if (status != MKFS_STATUS_OK) {
            fclose(context->stream);
            free(context);
            return status;
        }
    }

    if ((media->size_bytes == 0U) || ((media->size_bytes % (uint64_t)options->sector_size) != 0U)) {
        fclose(context->stream);
        free(context);
        memset(media, 0, sizeof(*media));
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    media->context = context;
    media->read_at = raw_file_read_at;
    media->write_at = raw_file_write_at;
    media->zero_range = raw_file_zero_range;
    media->flush = raw_file_flush;
    media->close = raw_file_close;
    return MKFS_STATUS_OK;
}
