#include <byteio.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

BYTEIO_EXPORT int demo_use(byteio* io)
{
    unsigned char data[5];
    return !byteio_is_valid(io) || io->size_bytes != 64 ||
           byteio_write_at(io, 1, "ABC", 3) != BYTEIO_STATUS_OK ||
           byteio_fill_range(io, 2, 1, '!') != BYTEIO_STATUS_OK ||
           byteio_flush(io) != BYTEIO_STATUS_OK ||
           byteio_read_at(io, 0, data, sizeof(data)) != BYTEIO_STATUS_OK ||
           memcmp(data, "\0A!C", sizeof(data)) != 0 ||
           byteio_write_at(io, 64, NULL, 0) != BYTEIO_STATUS_OK ||
           byteio_fill_range(io, 64, 1, 0) != BYTEIO_STATUS_OUT_OF_RANGE;
}

typedef struct {
    byteio io;
    atomic_bool busy;
    unsigned char bytes[64];
} memory;

/* Only hold the lock for one bounded memory operation. */
static byteio_status transfer(byteio* io, uint64_t offset, uint64_t n,
                              void* dst, const void* src, int fill)
{
    byteio_status status = byteio_check_range(io, offset, n);
    if (status != BYTEIO_STATUS_OK || !n) return status;
    if (!dst && !src && fill < 0) return BYTEIO_STATUS_INVALID_ARGUMENT;
    memory* m = io->context;
    while (atomic_exchange(&m->busy, 1)) {}
    if (dst) memcpy(dst, m->bytes + offset, n);
    else if (src) memcpy(m->bytes + offset, src, n);
    else memset(m->bytes + offset, fill, n);
    atomic_store(&m->busy, 0);
    return BYTEIO_STATUS_OK;
}

static byteio_status BYTEIO_CALL read_at(byteio* b, uint64_t o, void* dst, uint64_t n)
{ return transfer(b, o, n, dst, NULL, -1); }
static byteio_status BYTEIO_CALL write_at(byteio* b, uint64_t o, const void* src, uint64_t n)
{ return transfer(b, o, n, NULL, src, -1); }
static byteio_status BYTEIO_CALL fill_range(byteio* b, uint64_t o, uint64_t n, uint8_t v)
{ return transfer(b, o, n, NULL, NULL, v); }
static byteio_status BYTEIO_CALL flush(byteio* b)
{ (void)b; return BYTEIO_STATUS_OK; }

BYTEIO_EXPORT byteio* demo_create(void)
{
    memory* m = calloc(1, sizeof(*m));
    if (!m) return NULL;
    atomic_init(&m->busy, 0);
    m->io = (byteio){BYTEIO_ABI_VERSION, sizeof(byteio), m, sizeof(m->bytes),
                     read_at, write_at, fill_range, flush};
    return &m->io;
}

BYTEIO_EXPORT void demo_destroy(byteio* io) { free(io->context); }
