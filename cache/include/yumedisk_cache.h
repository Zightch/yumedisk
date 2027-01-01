#ifndef YUMEDISK_CACHE_H
#define YUMEDISK_CACHE_H

#include <stdint.h>

#include "byteio.h"

#ifdef __cplusplus
extern "C" {
#endif

#define YUMEDISK_CACHE_ABI_VERSION 1u

typedef struct yumedisk_cache yumedisk_cache;

/* Configuration for one cache instance. Call yumedisk_cache_config_default
 * before changing fields. */
typedef struct yumedisk_cache_config {
    uint32_t abi_version;
    uint32_t struct_size;
    uint32_t block_size_bytes;
    uint32_t flush_io_parallelism;
    uint64_t fifo_capacity_blocks;
    uint64_t lru_capacity_blocks;
    uint64_t dirty_scan_interval_ms;
    uint64_t flush_merge_ttl_ms;
    uint64_t flush_pending_limit_bytes;
    uint64_t flush_batch_max_bytes;
    uint32_t readahead_bytes;
    uint32_t large_read_bypass_bytes;
    uint32_t large_write_bypass_bytes;
    uint32_t reserved;
} yumedisk_cache_config;

#if defined(_WIN32)
    #define YUMEDISK_CACHE_CALL __cdecl
    #define YUMEDISK_CACHE_EXPORT __declspec(dllexport)
#elif defined(__GNUC__)
    #define YUMEDISK_CACHE_CALL
    #define YUMEDISK_CACHE_EXPORT __attribute__((visibility("default")))
#else
    #define YUMEDISK_CACHE_CALL
    #define YUMEDISK_CACHE_EXPORT
#endif

YUMEDISK_CACHE_EXPORT int32_t YUMEDISK_CACHE_CALL
yumedisk_cache_config_default(yumedisk_cache_config* out);

/* Create a cache over a copied lower byteio descriptor. The lower provider
 * must stay alive until yumedisk_cache_destroy returns. */
YUMEDISK_CACHE_EXPORT int32_t YUMEDISK_CACHE_CALL
yumedisk_cache_create(
    const byteio* lower,
    const yumedisk_cache_config* config,
    yumedisk_cache** out_instance);

/* Borrow the instance's ByteIO descriptor. Valid until destroy; stop calls
 * before destroy. */
YUMEDISK_CACHE_EXPORT int32_t YUMEDISK_CACHE_CALL
yumedisk_cache_byteio(yumedisk_cache* instance, byteio** out_io);

/* Drain cache dirty blocks and call the lower ByteIO flush with a timeout. */
YUMEDISK_CACHE_EXPORT int32_t YUMEDISK_CACHE_CALL
yumedisk_cache_flush(yumedisk_cache* instance, uint64_t timeout_ms);

/* Returns 1 when the cache holds dirty data, 0 when clean, negative status on
 * an invalid/stale instance handle. */
YUMEDISK_CACHE_EXPORT int32_t YUMEDISK_CACHE_CALL
yumedisk_cache_is_dirty(yumedisk_cache* instance);

/* Stop accepting new work; subsequent ByteIO calls return INVALID_STATE. */
YUMEDISK_CACHE_EXPORT int32_t YUMEDISK_CACHE_CALL
yumedisk_cache_stop(yumedisk_cache* instance);

/* Reject stale pointers safely and release descriptor plus instance. */
YUMEDISK_CACHE_EXPORT void YUMEDISK_CACHE_CALL
yumedisk_cache_destroy(yumedisk_cache* instance);

#ifdef __cplusplus
}
#endif

#endif
