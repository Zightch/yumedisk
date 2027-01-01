#ifndef YUMEDISK_BYTEIO_TEST_COMPONENT_H
#define YUMEDISK_BYTEIO_TEST_COMPONENT_H

/* Test-only component entry shared by the three memory providers. The entry
 * only creates/destroys a test instance; every data operation goes through
 * the common byteio ABI. */

#define BYTEIO_TEST_FLAG_READ_ONLY (1u << 0)
#define BYTEIO_TEST_FLAG_FAIL_READ (1u << 1)
#define BYTEIO_TEST_FLAG_FAIL_WRITE (1u << 2)
#define BYTEIO_TEST_FLAG_FAIL_FILL (1u << 3)
#define BYTEIO_TEST_FLAG_FAIL_FLUSH (1u << 4)
#define BYTEIO_TEST_FLAG_SHORT_READ (1u << 5)
#define BYTEIO_TEST_FLAG_SHORT_WRITE (1u << 6)
#define BYTEIO_TEST_FLAG_GC_STRESS (1u << 7)

#include "../include/byteio.h"

typedef byteio* (BYTEIO_CALL *byteio_test_create_fn)(uint64_t size_bytes, uint32_t flags);
typedef void (BYTEIO_CALL *byteio_test_destroy_fn)(byteio* io);

#endif
