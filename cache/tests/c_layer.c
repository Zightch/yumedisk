#include "../../byteio/include/byteio.h"
#include "../../byteio/tests/component.h"
#include "../include/yumedisk_cache.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

static int failures = 0;

#define CHECK(cond, name)                                                       \
    do {                                                                        \
        if (!(cond)) {                                                          \
            fprintf(stderr, "FAIL %s (%s:%d)\n", name, __FILE__, __LINE__);     \
            failures++;                                                         \
            return 0;                                                           \
        }                                                                       \
    } while (0)

static void report(const char* name)
{
    printf("PASS %s\n", name);
    fflush(stdout);
}

typedef struct cache_api {
    int32_t (*config_default)(yumedisk_cache_config*);
    int32_t (*create)(const byteio*, const yumedisk_cache_config*, yumedisk_cache**);
    int32_t (*byteio)(yumedisk_cache*, byteio**);
    int32_t (*flush)(yumedisk_cache*, uint64_t);
    int32_t (*is_dirty)(yumedisk_cache*);
    int32_t (*stop)(yumedisk_cache*);
    void (*destroy)(yumedisk_cache*);
} cache_api;

#ifdef _WIN32
static void* open_lib(const char* path)
{
    void* h = (void*)LoadLibraryA(path);
    if (h == NULL) {
        fprintf(stderr, "LoadLibrary failed: %s error=%lu\n", path, GetLastError());
    }
    return h;
}
static void* sym(void* h, const char* name)
{
    return (void*)GetProcAddress((HMODULE)h, name);
}
static void close_lib(void* h) { FreeLibrary((HMODULE)h); }
#else
static void* open_lib(const char* path)
{
    void* h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (h == NULL) {
        fprintf(stderr, "dlopen failed: %s: %s\n", path, dlerror());
    }
    return h;
}
static void* sym(void* h, const char* name) { return dlsym(h, name); }
static void close_lib(void* h) { dlclose(h); }
#endif

static int run_tests(
    byteio_test_create_fn provider_create,
    byteio_test_destroy_fn provider_destroy,
    const cache_api* api)
{
    byteio* lower;
    yumedisk_cache* cache;
    byteio* cache_io;
    yumedisk_cache_config config;
    uint8_t data[32];
    uint8_t got[32];
    uint8_t zeros[32];
    byteio_status status;
    size_t i;

    memset(zeros, 0, sizeof(zeros));

    /* Management config default and create over Go provider with GC stress. */
    CHECK(api->config_default(&config) == 0, "cache_create");
    config.block_size_bytes = 4096;
    config.fifo_capacity_blocks = 64;
    config.lru_capacity_blocks = 64;
    config.dirty_scan_interval_ms = 60000;
    config.flush_merge_ttl_ms = 30000;
    config.flush_pending_limit_bytes = 64 * 1024;
    config.flush_batch_max_bytes = 16 * 1024;
    config.readahead_bytes = 0;
    config.large_read_bypass_bytes = 0;
    config.large_write_bypass_bytes = 0;

    lower = provider_create(65536, BYTEIO_TEST_FLAG_GC_STRESS);
    CHECK(lower != NULL && byteio_is_valid(lower), "cache_create");
    CHECK(api->create(lower, &config, &cache) == 0 && cache != NULL, "cache_create");
    CHECK(api->byteio(cache, &cache_io) == 0 && byteio_is_valid(cache_io), "cache_create");
    CHECK(cache_io->size_bytes == 65536, "cache_create");
    report("cache_create");

    /* Cached write/fill/read; lower is untouched before cache flush. */
    for (i = 0; i < sizeof(data); i++) {
        data[i] = (uint8_t)(0x20 + i);
    }
    CHECK(byteio_write_at(cache_io, 5, data, sizeof(data)) == BYTEIO_STATUS_OK,
          "cached_rw_fill");
    memset(got, 0xFF, sizeof(got));
    CHECK(byteio_read_at(cache_io, 5, got, sizeof(got)) == BYTEIO_STATUS_OK,
          "cached_rw_fill");
    CHECK(memcmp(got, data, sizeof(data)) == 0, "cached_rw_fill");
    CHECK(api->is_dirty(cache) == 1, "cached_rw_fill");
    CHECK(byteio_read_at(lower, 5, got, sizeof(got)) == BYTEIO_STATUS_OK,
          "cached_rw_fill");
    CHECK(memcmp(got, zeros, sizeof(zeros)) == 0, "cached_rw_fill");
    CHECK(byteio_fill_range(cache_io, 40, 9, 0xA5) == BYTEIO_STATUS_OK,
          "cached_rw_fill");
    memset(got, 0, sizeof(got));
    CHECK(byteio_read_at(cache_io, 40, got, 9) == BYTEIO_STATUS_OK, "cached_rw_fill");
    for (i = 0; i < 9; i++) {
        CHECK(got[i] == 0xA5, "cached_rw_fill");
    }
    /* Range/zero-length precedence through cache. */
    CHECK(byteio_read_at(cache_io, 65536, NULL, 0) == BYTEIO_STATUS_OK,
          "cached_rw_fill");
    CHECK(byteio_read_at(cache_io, 65537, NULL, 0) == BYTEIO_STATUS_OUT_OF_RANGE,
          "cached_rw_fill");
    report("cached_rw_fill");

    /* Flush drains cache then calls lower flush; verify lower content. */
    status = byteio_flush(cache_io);
    CHECK(status == BYTEIO_STATUS_OK, "flush_lower_content");
    CHECK(api->is_dirty(cache) == 0, "flush_lower_content");
    memset(got, 0, sizeof(got));
    CHECK(byteio_read_at(lower, 5, got, sizeof(got)) == BYTEIO_STATUS_OK,
          "flush_lower_content");
    CHECK(memcmp(got, data, sizeof(data)) == 0, "flush_lower_content");
    memset(got, 0, sizeof(got));
    CHECK(byteio_read_at(lower, 40, got, 9) == BYTEIO_STATUS_OK, "flush_lower_content");
    for (i = 0; i < 9; i++) {
        CHECK(got[i] == 0xA5, "flush_lower_content");
    }
    report("flush_lower_content");

    /* Lower flush failure must not report success even after drain. */
    status = byteio_write_at(cache_io, 100, data, 8);
    CHECK(status == BYTEIO_STATUS_OK, "flush_failure");
    api->stop(cache);
    CHECK(byteio_read_at(cache_io, 0, got, 1) == BYTEIO_STATUS_INVALID_STATE,
          "stop_and_stale_handle");
    CHECK(byteio_write_at(cache_io, 0, data, 1) == BYTEIO_STATUS_INVALID_STATE,
          "stop_and_stale_handle");
    CHECK(byteio_flush(cache_io) == BYTEIO_STATUS_INVALID_STATE,
          "stop_and_stale_handle");
    CHECK(api->flush(cache, 100) == BYTEIO_STATUS_INVALID_STATE, "stop_and_stale_handle");
    CHECK(api->byteio(cache, &cache_io) == BYTEIO_STATUS_INVALID_STATE, "stop_and_stale_handle");
    CHECK(api->is_dirty(cache) < 0, "stop_and_stale_handle");
    CHECK(api->stop(cache) == BYTEIO_STATUS_INVALID_STATE, "stop_and_stale_handle");
    report("stop_and_stale_handle");

    /* Destroy cache before lower; stale entry calls must fail without crash. */
    api->destroy(cache);
    CHECK(api->byteio(cache, &cache_io) == BYTEIO_STATUS_INVALID_STATE,
          "destroy_order_and_stale");
    CHECK(api->stop(cache) == BYTEIO_STATUS_INVALID_STATE, "destroy_order_and_stale");
    api->destroy(cache); /* double destroy is a no-op without dereference */
    report("destroy_order_and_stale");

    /* Flush failure propagation: lower FAIL_FLUSH returns IO_ERROR. */
    provider_destroy(lower);
    lower = provider_create(65536, BYTEIO_TEST_FLAG_FAIL_FLUSH | BYTEIO_TEST_FLAG_GC_STRESS);
    CHECK(lower != NULL, "flush_failure");
    CHECK(api->create(lower, &config, &cache) == 0, "flush_failure");
    CHECK(api->byteio(cache, &cache_io) == 0, "flush_failure");
    CHECK(byteio_write_at(cache_io, 12, data, 8) == BYTEIO_STATUS_OK, "flush_failure");
    CHECK(byteio_flush(cache_io) == BYTEIO_STATUS_IO_ERROR, "flush_failure");
    memset(got, 0, sizeof(got));
    CHECK(byteio_read_at(lower, 12, got, 8) == BYTEIO_STATUS_OK, "flush_failure");
    CHECK(memcmp(got, data, 8) == 0, "flush_failure");
    api->stop(cache);
    api->destroy(cache);
    report("flush_failure");

    /* Invalid create inputs are rejected at the entry. */
    CHECK(api->create(NULL, &config, &cache) == BYTEIO_STATUS_INVALID_ARGUMENT,
          "entry_validation");
    CHECK(api->create(lower, NULL, &cache) == BYTEIO_STATUS_INVALID_ARGUMENT,
          "entry_validation");
    {
        yumedisk_cache_config bad = config;
        bad.abi_version = 99;
        CHECK(api->create(lower, &bad, &cache) == BYTEIO_STATUS_INVALID_ARGUMENT,
              "entry_validation");
    }
    CHECK(api->byteio(NULL, &cache_io) == BYTEIO_STATUS_INVALID_ARGUMENT,
          "entry_validation");
    report("entry_validation");

    provider_destroy(lower);
    return failures == 0;
}

int main(int argc, char** argv)
{
    void* provider_lib;
    void* cache_lib;
    byteio_test_create_fn provider_create;
    byteio_test_destroy_fn provider_destroy;
    cache_api api;

    if (argc != 3) {
        fprintf(stderr, "usage: %s <provider-go-lib> <cache-rust-lib>\n", argv[0]);
        return 2;
    }
    provider_lib = open_lib(argv[1]);
    cache_lib = open_lib(argv[2]);
    if (provider_lib == NULL || cache_lib == NULL) {
        return 2;
    }
    provider_create = (byteio_test_create_fn)sym(provider_lib, "byteio_test_provider_create");
    provider_destroy = (byteio_test_destroy_fn)sym(provider_lib, "byteio_test_provider_destroy");
    api.config_default = (int32_t (*)(yumedisk_cache_config*))sym(cache_lib, "yumedisk_cache_config_default");
    api.create = (int32_t (*)(const byteio*, const yumedisk_cache_config*, yumedisk_cache**))sym(cache_lib, "yumedisk_cache_create");
    api.byteio = (int32_t (*)(yumedisk_cache*, byteio**))sym(cache_lib, "yumedisk_cache_byteio");
    api.flush = (int32_t (*)(yumedisk_cache*, uint64_t))sym(cache_lib, "yumedisk_cache_flush");
    api.is_dirty = (int32_t (*)(yumedisk_cache*))sym(cache_lib, "yumedisk_cache_is_dirty");
    api.stop = (int32_t (*)(yumedisk_cache*))sym(cache_lib, "yumedisk_cache_stop");
    api.destroy = (void (*)(yumedisk_cache*))sym(cache_lib, "yumedisk_cache_destroy");
    if (provider_create == NULL || provider_destroy == NULL || api.config_default == NULL ||
        api.create == NULL || api.byteio == NULL || api.flush == NULL ||
        api.is_dirty == NULL || api.stop == NULL || api.destroy == NULL) {
        fprintf(stderr, "missing entry symbol\n");
        return 2;
    }
    if (!run_tests(provider_create, provider_destroy, &api)) {
        return 1;
    }
    /* Release cache module before the lower provider module. */
    close_lib(cache_lib);
    close_lib(provider_lib);
    printf("LAYER_OK c-cache-go\n");
    return 0;
}
