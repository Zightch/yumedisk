#include "handle/handle.h"
#include <stdio.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "line %d failed: %s\n", __LINE__, #expr); return 1; \
} } while (0)

static UINT32 destroyed;

static void Destroy(AK_OBJECT_HEADER* object)
{
    (void)object;
    ++destroyed;
}

int main(void)
{
    AK_HANDLE_ENTRY disk_entries[2] = {0}, session_entries[2] = {0};
    AK_HANDLE_TABLE disks = AK_HANDLE_TABLE_INIT(disk_entries, AkObjectTypeDisk);
    AK_HANDLE_TABLE sessions = AK_HANDLE_TABLE_INIT(session_entries, AkObjectTypeSession);
    AK_OBJECT_HEADER first = {0}, next = {0};
    AK_OBJECT_HEADER* pin;
    AK_OBJECT_HEADER* found;
    UINT32 stale, live, session, generation;

    first.OnLastRelease = next.OnLastRelease = Destroy;
    first.RefCount = next.RefCount = 1;
    /* Index zero is reserved. Each table has one usable slot. */
    CHECK(AkHandleAllocate(&disks, &first, &stale) == AK_STATUS_SUCCESS);
    CHECK(stale == 0x80008001u);
    CHECK(AkHandleAllocate(&sessions, &next, &session) == AK_STATUS_SUCCESS);
    CHECK(session == 0x00008001u);
    CHECK(AkHandleLookup(&disks, session, &found) == AK_STATUS_NOT_FOUND);
    CHECK(found == NULL);
    AkHandleRetire(&sessions, stale);
    CHECK(AkHandleLookup(&sessions, session, &found) == AK_STATUS_SUCCESS);
    CHECK(found == &next);
    AkObjectRelease(found);
    AkHandleRetire(&sessions, session);

    CHECK(AkHandleLookup(&disks, stale, &pin) == AK_STATUS_SUCCESS);
    CHECK(pin == &first);
    AkObjectRelease(&first);
    AkHandleRetire(&disks, stale);
    AkHandleRetire(&disks, stale);
    CHECK(destroyed == 0 && pin->RefCount == 1);
    AkObjectRelease(pin);
    CHECK(destroyed == 1);

    /* Exercise the complete 16-bit generation space without private test hooks. */
    for (generation = 2; generation <= 0xffffu; ++generation) {
        CHECK(AkHandleAllocate(&disks, &next, &live) == AK_STATUS_SUCCESS);
        CHECK(live != stale);
        AkHandleRetire(&disks, stale);
        CHECK(AkHandleLookup(&disks, stale, &found) == AK_STATUS_NOT_FOUND);
        CHECK(AkHandleLookup(&disks, live, &found) == AK_STATUS_SUCCESS);
        CHECK(found == &next);
        AkObjectRelease(found);
        AkHandleRetire(&disks, live);
    }
    CHECK(AkHandleAllocate(&disks, &next, &live) == AK_STATUS_INSUFFICIENT_RESOURCES);
    CHECK(live == 0 && next.RefCount == 1);
    AkObjectRelease(&next);
    CHECK(destroyed == 2);
    return 0;
}
