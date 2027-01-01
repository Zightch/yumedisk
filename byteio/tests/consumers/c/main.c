#include "../../../include/byteio.h"
#include "../../component.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#include <pthread.h>
#endif

static int failures = 0;

#define CHECK(cond, name)                                                       \
    do {                                                                        \
        if (!(cond)) {                                                          \
            fprintf(stderr, "FAIL %s (%s:%d)\n", name, __FILE__, __LINE__);     \
            failures++;                                                         \
            return;                                                             \
        }                                                                       \
    } while (0)

static void report(const char* name)
{
    printf("PASS %s\n", name);
    fflush(stdout);
}

typedef struct worker_args {
    byteio* io;
    uint8_t value;
    uint64_t region;
} worker_args;

#ifdef _WIN32
static DWORD WINAPI worker_main(LPVOID raw)
#else
static void* worker_main(void* raw)
#endif
{
    worker_args* args = (worker_args*)raw;
    uint8_t pattern[8];
    uint8_t got[8];
    int i;
    int failed = 0;

    memset(pattern, 0xCC, sizeof(pattern));
    for (i = 0; i < 60; i++) {
        uint64_t slot = args->region + (uint64_t)(i % 8) * 8u;
        if (byteio_fill_range(args->io, args->region, 256, args->value) != BYTEIO_STATUS_OK) {
            failed = 1;
            break;
        }
        if (byteio_write_at(args->io, slot, pattern, sizeof(pattern)) != BYTEIO_STATUS_OK) {
            failed = 1;
            break;
        }
        if (byteio_read_at(args->io, slot, got, sizeof(got)) != BYTEIO_STATUS_OK) {
            failed = 1;
            break;
        }
        if (memcmp(got, pattern, sizeof(got)) != 0) {
            failed = 1;
            break;
        }
    }
    if (!failed) {
        if (byteio_fill_range(args->io, args->region, 256, args->value) != BYTEIO_STATUS_OK) {
            failed = 1;
        }
    }
    if (!failed) {
        memset(pattern, 0xCC, sizeof(pattern));
        if (byteio_write_at(args->io, args->region, pattern, sizeof(pattern)) != BYTEIO_STATUS_OK) {
            failed = 1;
        }
    }
#ifdef _WIN32
    return (DWORD)(uintptr_t)failed;
#else
    return (void*)(uintptr_t)failed;
#endif
}

static int run_concurrency(byteio_test_create_fn create, byteio_test_destroy_fn destroy)
{
    byteio* io = create(2048, 0);
    worker_args args[4];
    uint64_t worker;
    int ok = 1;
    byteio_status status;

    if (io == NULL) {
        return 0;
    }
#ifdef _WIN32
    {
        HANDLE handles[4];
        for (worker = 0; worker < 4; worker++) {
            args[worker].io = io;
            args[worker].value = (uint8_t)(worker + 1);
            args[worker].region = worker * 256;
            handles[worker] = CreateThread(NULL, 0, worker_main, &args[worker], 0, NULL);
            if (handles[worker] == NULL) {
                ok = 0;
            }
        }
        for (worker = 0; worker < 4; worker++) {
            if (handles[worker] != NULL) {
                DWORD result = 1;
                WaitForSingleObject(handles[worker], INFINITE);
                GetExitCodeThread(handles[worker], &result);
                if (result != 0) {
                    ok = 0;
                }
                CloseHandle(handles[worker]);
            }
        }
    }
#else
    {
        pthread_t threads[4];
        for (worker = 0; worker < 4; worker++) {
            args[worker].io = io;
            args[worker].value = (uint8_t)(worker + 1);
            args[worker].region = worker * 256;
            if (pthread_create(&threads[worker], NULL, worker_main, &args[worker]) != 0) {
                ok = 0;
            }
        }
        for (worker = 0; worker < 4; worker++) {
            void* result = NULL;
            pthread_join(threads[worker], &result);
            if ((uintptr_t)result != 0) {
                ok = 0;
            }
        }
    }
#endif
    if (ok) {
        for (worker = 0; worker < 4; worker++) {
            uint8_t region[256];
            uint64_t i;
            status = byteio_read_at(io, worker * 256, region, sizeof(region));
            if (status != BYTEIO_STATUS_OK) {
                ok = 0;
                break;
            }
            for (i = 0; i < 8; i++) {
                if (region[i] != 0xCC) {
                    ok = 0;
                }
            }
            for (i = 8; i < 256; i++) {
                if (region[i] != (uint8_t)(worker + 1)) {
                    ok = 0;
                }
            }
        }
        if (ok && byteio_flush(io) != BYTEIO_STATUS_OK) {
            ok = 0;
        }
    }
    destroy(io);
    return ok;
}

static void test_provider(
    byteio_test_create_fn create,
    byteio_test_destroy_fn destroy,
    const char* path)
{
    byteio* io;
    byteio_status status;
    uint8_t buffer[128];
    uint8_t data[32];
    uint8_t zero = 0;

    (void)path;
    CHECK(sizeof(byteio) == 56, "layout");
    CHECK(offsetof(byteio, abi_version) == 0 && offsetof(byteio, struct_size) == 4 &&
              offsetof(byteio, context) == 8 && offsetof(byteio, size_bytes) == 16 &&
              offsetof(byteio, read_at) == 24 && offsetof(byteio, write_at) == 32 &&
              offsetof(byteio, fill_range) == 40 && offsetof(byteio, flush) == 48,
          "layout");

    io = create(64, 0);
    CHECK(io != NULL && byteio_is_valid(io), "layout");
    CHECK(io->abi_version == BYTEIO_ABI_VERSION && io->struct_size == sizeof(byteio),
          "layout");
    CHECK(io->size_bytes == 64, "layout");
    report("layout");

    memset(buffer, 0xFF, sizeof(buffer));
    status = byteio_read_at(io, 0, buffer, 64);
    CHECK(status == BYTEIO_STATUS_OK, "initial_read");
    {
        int i;
        for (i = 0; i < 64; i++) {
            if (buffer[i] != 0) {
                break;
            }
        }
        CHECK(i == 64, "initial_read");
    }
    report("initial_read");

    for (size_t i = 0; i < 10; i++) {
        data[i] = (uint8_t)(0x10 + i);
    }
    status = byteio_write_at(io, 3, data, 10);
    CHECK(status == BYTEIO_STATUS_OK, "unaligned_cross_write");
    memset(buffer, 0xFF, sizeof(buffer));
    status = byteio_read_at(io, 0, buffer, 20);
    CHECK(status == BYTEIO_STATUS_OK, "unaligned_cross_write");
    {
        size_t i;
        for (i = 0; i < 20; i++) {
            uint8_t expected = (i >= 3 && i < 13) ? (uint8_t)(0x10 + (i - 3)) : 0;
            if (buffer[i] != expected) {
                break;
            }
        }
        CHECK(i == 20, "unaligned_cross_write");
    }

    status = byteio_fill_range(io, 13, 7, 0xA5);
    CHECK(status == BYTEIO_STATUS_OK, "fill_sentinel");
    memset(buffer, 0xFF, sizeof(buffer));
    status = byteio_read_at(io, 10, buffer, 14);
    CHECK(status == BYTEIO_STATUS_OK, "fill_sentinel");
    CHECK(buffer[0] == data[7] && buffer[1] == data[8] && buffer[2] == data[9],
          "fill_sentinel");
    CHECK(buffer[3] == 0xA5 && buffer[9] == 0xA5, "fill_sentinel");
    CHECK(buffer[10] == 0 && buffer[13] == 0, "fill_sentinel");
    report("unaligned_cross_write");
    report("fill_sentinel");

    status = byteio_read_at(io, 64, NULL, 0);
    CHECK(status == BYTEIO_STATUS_OK, "zero_and_range");
    status = byteio_write_at(io, 64, NULL, 0);
    CHECK(status == BYTEIO_STATUS_OK, "zero_and_range");
    status = byteio_fill_range(io, 64, 0, 0x7F);
    CHECK(status == BYTEIO_STATUS_OK, "zero_and_range");
    CHECK(byteio_read_at(io, 65, buffer, 0) == BYTEIO_STATUS_OUT_OF_RANGE,
          "zero_and_range");
    CHECK(byteio_write_at(io, 64, buffer, 1) == BYTEIO_STATUS_OUT_OF_RANGE,
          "zero_and_range");
    CHECK(byteio_read_at(io, UINT64_MAX, buffer, 1) == BYTEIO_STATUS_OUT_OF_RANGE,
          "zero_and_range");
    CHECK(byteio_write_at(io, 1, buffer, UINT64_MAX) == BYTEIO_STATUS_OUT_OF_RANGE,
          "zero_and_range");
    CHECK(byteio_fill_range(io, 64, 1, 0) == BYTEIO_STATUS_OUT_OF_RANGE,
          "zero_and_range");
    CHECK(byteio_read_at(io, 0, NULL, 1) == BYTEIO_STATUS_INVALID_ARGUMENT,
          "zero_and_range");
    CHECK(byteio_write_at(io, 0, NULL, 1) == BYTEIO_STATUS_INVALID_ARGUMENT,
          "zero_and_range");
    report("zero_and_range");
    destroy(io);

    {
        byteio* ro = create(32, BYTEIO_TEST_FLAG_READ_ONLY);
        uint8_t ro_data[4] = {1, 2, 3, 4};
        CHECK(ro != NULL && byteio_is_valid(ro), "readonly");
        CHECK(byteio_write_at(ro, 0, ro_data, 4) == BYTEIO_STATUS_READ_ONLY, "readonly");
        CHECK(byteio_fill_range(ro, 0, 4, 9) == BYTEIO_STATUS_READ_ONLY, "readonly");
        CHECK(byteio_write_at(ro, 32, NULL, 0) == BYTEIO_STATUS_OK, "readonly");
        CHECK(byteio_fill_range(ro, 32, 0, 9) == BYTEIO_STATUS_OK, "readonly");
        CHECK(byteio_write_at(ro, 33, NULL, 0) == BYTEIO_STATUS_OUT_OF_RANGE, "readonly");
        CHECK(byteio_read_at(ro, 0, ro_data, 4) == BYTEIO_STATUS_OK, "readonly");
        CHECK(ro_data[0] == 0, "readonly");
        destroy(ro);
        report("readonly");
    }

    {
        byteio* bad;
        uint8_t scratch[8] = {0};
        bad = create(32, BYTEIO_TEST_FLAG_FAIL_READ);
        CHECK(byteio_read_at(bad, 0, scratch, 8) == BYTEIO_STATUS_IO_ERROR, "faults");
        destroy(bad);
        bad = create(32, BYTEIO_TEST_FLAG_FAIL_WRITE);
        CHECK(byteio_write_at(bad, 0, scratch, 8) == BYTEIO_STATUS_IO_ERROR, "faults");
        destroy(bad);
        bad = create(32, BYTEIO_TEST_FLAG_FAIL_FILL);
        CHECK(byteio_fill_range(bad, 0, 8, 1) == BYTEIO_STATUS_IO_ERROR, "faults");
        destroy(bad);
        bad = create(32, BYTEIO_TEST_FLAG_FAIL_FLUSH);
        CHECK(byteio_flush(bad) == BYTEIO_STATUS_IO_ERROR, "faults");
        destroy(bad);
        bad = create(32, BYTEIO_TEST_FLAG_SHORT_READ);
        CHECK(byteio_read_at(bad, 0, scratch, 8) == BYTEIO_STATUS_IO_ERROR, "faults");
        destroy(bad);
        bad = create(32, BYTEIO_TEST_FLAG_SHORT_WRITE);
        CHECK(byteio_write_at(bad, 0, scratch, 8) == BYTEIO_STATUS_IO_ERROR, "faults");
        destroy(bad);
        report("faults");
    }

    io = create(32, 0);
    {
        uint8_t a[4] = {1, 1, 1, 1};
        uint8_t b[4] = {2, 2, 2, 2};
        uint8_t c[2] = {3, 3};
        CHECK(byteio_write_at(io, 0, a, 4) == BYTEIO_STATUS_OK, "flush_order");
        CHECK(byteio_fill_range(io, 4, 4, 0x22) == BYTEIO_STATUS_OK, "flush_order");
        CHECK(byteio_write_at(io, 8, c, 2) == BYTEIO_STATUS_OK, "flush_order");
        CHECK(byteio_write_at(io, 0, b, 4) == BYTEIO_STATUS_OK, "flush_order");
        CHECK(byteio_flush(io) == BYTEIO_STATUS_OK, "flush_order");
        memset(buffer, 0, sizeof(buffer));
        CHECK(byteio_read_at(io, 0, buffer, 10) == BYTEIO_STATUS_OK, "flush_order");
        CHECK(buffer[0] == 2 && buffer[3] == 2 && buffer[4] == 0x22 &&
                  buffer[7] == 0x22 && buffer[8] == 3 && buffer[9] == 3,
              "flush_order");
    }
    destroy(io);
    report("flush_order");

    CHECK(run_concurrency(create, destroy), "concurrency");
    report("concurrency");

    {
        byteio* original = create(32, 0);
        byteio copy;
        uint8_t out[8];
        CHECK(original != NULL && byteio_is_valid(original), "lifecycle");
        copy = *original;
        CHECK(byteio_is_valid(&copy) && copy.size_bytes == 32, "lifecycle");
        CHECK(byteio_write_at(original, 0, "original", 8) == BYTEIO_STATUS_OK, "lifecycle");
        CHECK(byteio_read_at(&copy, 0, out, 8) == BYTEIO_STATUS_OK, "lifecycle");
        CHECK(memcmp(out, "original", 8) == 0, "lifecycle");
        CHECK(byteio_write_at(&copy, 8, "copycopy", 8) == BYTEIO_STATUS_OK, "lifecycle");
        CHECK(byteio_read_at(original, 8, out, 8) == BYTEIO_STATUS_OK, "lifecycle");
        CHECK(memcmp(out, "copycopy", 8) == 0, "lifecycle");
        destroy(original);
        report("lifecycle");
    }

    {
        byteio* real = create(16, 0);
        byteio fake;
        CHECK(real != NULL, "abi_validation");
        CHECK(byteio_read_at(NULL, 0, buffer, 1) == BYTEIO_STATUS_INVALID_ARGUMENT,
              "abi_validation");
        fake = *real;
        fake.abi_version = 99;
        CHECK(byteio_read_at(&fake, 0, buffer, 1) == BYTEIO_STATUS_INVALID_ARGUMENT,
              "abi_validation");
        fake = *real;
        fake.struct_size = 32;
        CHECK(byteio_write_at(&fake, 0, buffer, 1) == BYTEIO_STATUS_INVALID_ARGUMENT,
              "abi_validation");
        fake = *real;
        fake.flush = NULL;
        CHECK(byteio_flush(&fake) == BYTEIO_STATUS_INVALID_ARGUMENT, "abi_validation");
        CHECK(byteio_flush(real) == BYTEIO_STATUS_OK, "abi_validation");
        (void)zero;
        destroy(real);
        report("abi_validation");
    }
}

int main(int argc, char** argv)
{
    void* handle;
    byteio_test_create_fn create;
    byteio_test_destroy_fn destroy;

    if (argc != 2) {
        fprintf(stderr, "usage: %s <provider-library>\n", argv[0]);
        return 2;
    }
#ifdef _WIN32
    handle = (void*)LoadLibraryA(argv[1]);
    if (handle == NULL) {
        fprintf(stderr, "load failed: %s error=%lu\n", argv[1], GetLastError());
        return 2;
    }
    create = (byteio_test_create_fn)(void*)GetProcAddress((HMODULE)handle,
                                                          "byteio_test_provider_create");
    destroy = (byteio_test_destroy_fn)(void*)GetProcAddress((HMODULE)handle,
                                                           "byteio_test_provider_destroy");
#else
    handle = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (handle == NULL) {
        fprintf(stderr, "load failed: %s: %s\n", argv[1], dlerror());
        return 2;
    }
    create = (byteio_test_create_fn)dlsym(handle, "byteio_test_provider_create");
    destroy = (byteio_test_destroy_fn)dlsym(handle, "byteio_test_provider_destroy");
#endif
    if (create == NULL || destroy == NULL) {
        fprintf(stderr, "missing provider entry in %s\n", argv[1]);
        return 2;
    }
    test_provider(create, destroy, argv[1]);
#ifdef _WIN32
    FreeLibrary((HMODULE)handle);
#else
    dlclose(handle);
#endif
    if (failures != 0) {
        return 1;
    }
    printf("MATRIX_OK c-consumer %s\n", argv[1]);
    return 0;
}
