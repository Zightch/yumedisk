#include "session/session_handle.h"

#if defined(_WIN32) && !defined(_WIN64)
#error "AppKernel session handles require a 64-bit build"
#endif

typedef char AkSessionHandleRequires64BitBuild[(sizeof(void*) == 8) ? 1 : -1];

#define AK_SESSION_HANDLE_BUCKET_COUNT 256u
#define AK_SESSION_HANDLE_TAG ((ULONG_PTR)2u)
#define AK_SESSION_HANDLE_MASK ((ULONG_PTR)3u)

typedef struct AK_SESSION_HANDLE_BUCKET {
    SRWLOCK Lock;
    AK_SESSION_ENTRY* Head;
} AK_SESSION_HANDLE_BUCKET;

static AK_SESSION_HANDLE_BUCKET g_AkSessionHandleBuckets[AK_SESSION_HANDLE_BUCKET_COUNT];
static INIT_ONCE g_AkSessionHandleInitOnce = INIT_ONCE_STATIC_INIT;
static volatile LONG64 g_AkSessionNextId = 0;

static BOOL CALLBACK AkSessionHandleTableInit(
    PINIT_ONCE init_once,
    PVOID parameter,
    PVOID* context)
{
    UINT32 index;

    (void)init_once;
    (void)parameter;
    if (context != NULL) {
        *context = NULL;
    }

    for (index = 0u; index < AK_SESSION_HANDLE_BUCKET_COUNT; ++index) {
        InitializeSRWLock(&g_AkSessionHandleBuckets[index].Lock);
        g_AkSessionHandleBuckets[index].Head = NULL;
    }

    return TRUE;
}

static void AkSessionHandleTableEnsureInit(void)
{
    (void)InitOnceExecuteOnce(
        &g_AkSessionHandleInitOnce,
        AkSessionHandleTableInit,
        NULL,
        NULL);
}

static AK_SESSION_HANDLE_BUCKET* AkSessionHandleBucketForId(
    AK_SESSION_ID id)
{
    return &g_AkSessionHandleBuckets[
        (UINT32)(id % (AK_SESSION_ID)AK_SESSION_HANDLE_BUCKET_COUNT)];
}

static AK_STATUS AkSessionAllocateId(
    AK_SESSION_ID* out_id)
{
    LONG64 next_id;

    next_id = InterlockedIncrement64(&g_AkSessionNextId);
    if (next_id <= 0) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    /* 编码占掉低两位；实际不可能耗尽，但仍不回绕。 */
    if ((UINT64)next_id > (UINT64)((~(ULONG_PTR)0) >> 2)) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    *out_id = (AK_SESSION_ID)next_id;
    return AK_STATUS_SUCCESS;
}

static AK_SESSION_ID AkSessionDecodeHandle(
    AK_SESSION* handle)
{
    ULONG_PTR value;

    value = (ULONG_PTR)handle;
    if ((value & AK_SESSION_HANDLE_MASK) != AK_SESSION_HANDLE_TAG) {
        return 0ull;
    }

    return (AK_SESSION_ID)(value >> 2);
}

AK_SESSION* AkSessionHandleFromEntry(
    const AK_SESSION_ENTRY* entry)
{
    if (entry == NULL) {
        return NULL;
    }

    return (AK_SESSION*)(ULONG_PTR)(
        ((ULONG_PTR)entry->Id << 2) | AK_SESSION_HANDLE_TAG);
}

AK_STATUS AkSessionHandleCreate(
    AK_SESSION* object,
    AK_SESSION_ENTRY** out_entry)
{
    AK_SESSION_ENTRY* entry;
    AK_SESSION_HANDLE_BUCKET* bucket;
    AK_SESSION_ID id;
    AK_STATUS status;

    if ((object == NULL) || (out_entry == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    *out_entry = NULL;

    AkSessionHandleTableEnsureInit();

    status = AkSessionAllocateId(&id);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    entry = (AK_SESSION_ENTRY*)AkAllocZero(sizeof(*entry));
    if (entry == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    entry->Id = id;
    entry->Object = object;
    entry->Refs = 1;
    entry->Retired = 0;
    entry->HashNext = NULL;

    bucket = AkSessionHandleBucketForId(id);
    AcquireSRWLockExclusive(&bucket->Lock);
    entry->HashNext = bucket->Head;
    bucket->Head = entry;
    ReleaseSRWLockExclusive(&bucket->Lock);

    *out_entry = entry;
    return AK_STATUS_SUCCESS;
}

AK_STATUS AkSessionLookupPin(
    AK_SESSION* handle,
    AK_SESSION_ENTRY** out_entry)
{
    AK_SESSION_ENTRY* entry;
    AK_SESSION_HANDLE_BUCKET* bucket;
    AK_SESSION_ID id;

    if (handle == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    if (out_entry == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    *out_entry = NULL;

    id = AkSessionDecodeHandle(handle);
    if (id == 0ull) {
        return AK_STATUS_NOT_FOUND;
    }

    AkSessionHandleTableEnsureInit();

    bucket = AkSessionHandleBucketForId(id);
    AcquireSRWLockShared(&bucket->Lock);

    entry = bucket->Head;
    while ((entry != NULL) && (entry->Id != id)) {
        entry = entry->HashNext;
    }

    if ((entry == NULL) || (InterlockedCompareExchange(&entry->Retired, 0, 0) != 0)) {
        ReleaseSRWLockShared(&bucket->Lock);
        return AK_STATUS_NOT_FOUND;
    }

    (void)InterlockedIncrement(&entry->Refs);
    ReleaseSRWLockShared(&bucket->Lock);

    *out_entry = entry;
    return AK_STATUS_SUCCESS;
}

VOID AkSessionAddRef(
    AK_SESSION_ENTRY* entry)
{
    if (entry == NULL) {
        return;
    }

    (void)InterlockedIncrement(&entry->Refs);
}

VOID AkSessionReleaseEntry(
    AK_SESSION_ENTRY* entry)
{
    AK_SESSION* session;
    LONG remaining;

    if (entry == NULL) {
        return;
    }

    session = entry->Object;

    /* 与 AkSessionWaitForFinalRef 用同一把叶子锁同步：最后一次外部释放把
       Refs 降到 1 时唤醒 close。entry 不会在这里释放——close 仍持有自己的
       一份引用，负责最终的销毁。 */
    AcquireSRWLockExclusive(&session->PinLock);
    remaining = InterlockedDecrement(&entry->Refs);
    if (remaining <= 1) {
        WakeAllConditionVariable(&session->PinDrainCondition);
    }
    ReleaseSRWLockExclusive(&session->PinLock);
}

VOID AkSessionRetireEntry(
    AK_SESSION_ENTRY* entry)
{
    AK_SESSION_HANDLE_BUCKET* bucket;
    AK_SESSION_ENTRY** link;
    BOOLEAN first_retire;

    if (entry == NULL) {
        return;
    }

    first_retire = FALSE;

    bucket = AkSessionHandleBucketForId(entry->Id);
    AcquireSRWLockExclusive(&bucket->Lock);
    if (InterlockedCompareExchange(&entry->Retired, 1, 0) == 0) {
        first_retire = TRUE;
        link = &bucket->Head;
        while (*link != NULL) {
            if (*link == entry) {
                *link = entry->HashNext;
                break;
            }

            link = &(*link)->HashNext;
        }
        entry->HashNext = NULL;
    }
    ReleaseSRWLockExclusive(&bucket->Lock);

    /* 只有第一次 retire 才能归还句柄表那一份引用。重复 retire 若再减一次，
       Refs 会在 close 的 pin 之外被多减，close 可能提前销毁仍在被查询的
       session。 */
    if (!first_retire) {
        return;
    }

    /* 归还会话句柄表自身那一份引用；close 的 pin 仍在。 */
    AcquireSRWLockExclusive(&entry->Object->PinLock);
    if (InterlockedDecrement(&entry->Refs) <= 1) {
        WakeAllConditionVariable(&entry->Object->PinDrainCondition);
    }
    ReleaseSRWLockExclusive(&entry->Object->PinLock);
}

VOID AkSessionWaitForFinalRef(
    AK_SESSION_ENTRY* entry)
{
    AK_SESSION* session;

    if (entry == NULL) {
        return;
    }

    session = entry->Object;

    AcquireSRWLockExclusive(&session->PinLock);
    while (InterlockedCompareExchange(&entry->Refs, 0, 0) > 1) {
        (void)SleepConditionVariableSRW(
            &session->PinDrainCondition,
            &session->PinLock,
            INFINITE,
            0u);
    }
    ReleaseSRWLockExclusive(&session->PinLock);
}
