#include "disk/handle/handle.h"

#include "session/session.h"

#if defined(_WIN32) && !defined(_WIN64)
#error "AppKernel disk handles require a 64-bit build"
#endif

/* 32 位构建无法把 64 位 id 放进指针；这里再给一个编译期断言，避免将来有人
   在没有重新设计句柄编码的情况下把目标切成 Win32。 */
typedef char AkDiskHandleRequires64BitBuild[(sizeof(void*) == 8) ? 1 : -1];

#define AK_DISK_HANDLE_BUCKET_COUNT 256u
#define AK_DISK_HANDLE_TAG ((ULONG_PTR)1u)
#define AK_DISK_HANDLE_MASK ((ULONG_PTR)3u)

typedef struct AK_DISK_HANDLE_BUCKET {
    SRWLOCK Lock;
    AK_DISK_ENTRY* Head;
} AK_DISK_HANDLE_BUCKET;

static AK_DISK_HANDLE_BUCKET g_AkDiskHandleBuckets[AK_DISK_HANDLE_BUCKET_COUNT];
static INIT_ONCE g_AkDiskHandleInitOnce = INIT_ONCE_STATIC_INIT;
/* 0 表示“尚未分配”；第一次 InterlockedIncrement64 得到 1。id 永不复用，
   耗尽后返回 INSUFFICIENT_RESOURCES，不回绕。 */
static volatile LONG64 g_AkDiskNextId = 0;

static BOOL CALLBACK AkDiskHandleTableInit(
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

    for (index = 0u; index < AK_DISK_HANDLE_BUCKET_COUNT; ++index) {
        InitializeSRWLock(&g_AkDiskHandleBuckets[index].Lock);
        g_AkDiskHandleBuckets[index].Head = NULL;
    }

    return TRUE;
}

static void AkDiskHandleTableEnsureInit(void)
{
    (void)InitOnceExecuteOnce(
        &g_AkDiskHandleInitOnce,
        AkDiskHandleTableInit,
        NULL,
        NULL);
}

static AK_DISK_HANDLE_BUCKET* AkDiskHandleBucketForId(
    AK_DISK_ID id)
{
    return &g_AkDiskHandleBuckets[(UINT32)(id % (AK_DISK_ID)AK_DISK_HANDLE_BUCKET_COUNT)];
}

static AK_STATUS AkDiskAllocateId(
    AK_DISK_ID* out_id)
{
    LONG64 next_id;

    next_id = InterlockedIncrement64(&g_AkDiskNextId);
    if (next_id <= 0) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    /* 编码占掉低两位；实际不可能耗尽，但仍不回绕。 */
    if ((UINT64)next_id > (UINT64)((~(ULONG_PTR)0) >> 2)) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    *out_id = (AK_DISK_ID)next_id;
    return AK_STATUS_SUCCESS;
}

static AK_DISK_ID AkDiskDecodeHandle(
    AK_DISK* handle)
{
    ULONG_PTR value;

    value = (ULONG_PTR)handle;
    if ((value & AK_DISK_HANDLE_MASK) != AK_DISK_HANDLE_TAG) {
        return 0ull;
    }

    return (AK_DISK_ID)(value >> 2);
}

AK_DISK* AkDiskHandleFromEntry(
    const AK_DISK_ENTRY* entry)
{
    if (entry == NULL) {
        return NULL;
    }

    return (AK_DISK*)(ULONG_PTR)(((ULONG_PTR)entry->Id << 2) | AK_DISK_HANDLE_TAG);
}

static void AkDiskFreeEntry(
    AK_DISK_ENTRY* entry)
{
    AK_SESSION_ENTRY* session_entry;
    AK_DISK* object;

    if (entry == NULL) {
        return;
    }

    session_entry = entry->SessionEntry;
    object = entry->Object;

    AkFree(object);
    AkFree(entry);

    /* 盘 entry 持有 session 引用直到这里：归还后 AkClose 才可能观察到
       Refs 降到 1。释放 entry 之后不再访问 session。 */
    if (session_entry != NULL) {
        AkSessionReleaseEntry(session_entry);
    }
}

AK_STATUS AkDiskHandleCreate(
    AK_SESSION_ENTRY* session_entry,
    AK_DISK* object,
    AK_DISK_ENTRY** out_entry)
{
    AK_DISK_ENTRY* entry;
    AK_DISK_HANDLE_BUCKET* bucket;
    AK_DISK_ID id;
    AK_STATUS status;

    if ((session_entry == NULL) || (object == NULL) || (out_entry == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    *out_entry = NULL;

    AkDiskHandleTableEnsureInit();

    status = AkDiskAllocateId(&id);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    entry = (AK_DISK_ENTRY*)AkAllocZero(sizeof(*entry));
    if (entry == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    entry->Id = id;
    entry->Session = session_entry->Object;
    entry->SessionEntry = session_entry;
    entry->Object = object;
    entry->Refs = 1;
    entry->Retired = 0;
    entry->HashNext = NULL;
    entry->SessionNext = NULL;

    /* 在持有会话 LifecycleLock 共享门时调用：close 的独占门保证它不会在
       这里 retire session entry。 */
    AkSessionAddRef(session_entry);

    bucket = AkDiskHandleBucketForId(id);
    AcquireSRWLockExclusive(&bucket->Lock);
    entry->HashNext = bucket->Head;
    bucket->Head = entry;
    ReleaseSRWLockExclusive(&bucket->Lock);

    *out_entry = entry;
    return AK_STATUS_SUCCESS;
}

BOOLEAN AkDiskEntryIsRetired(
    const AK_DISK_ENTRY* entry)
{
    if (entry == NULL) {
        return TRUE;
    }

    return (BOOLEAN)(InterlockedCompareExchange(
        (volatile LONG*)&entry->Retired,
        0,
        0) != 0);
}

AK_STATUS AkDiskLookupPin(
    AK_DISK* handle,
    AK_DISK_ENTRY** out_entry)
{
    AK_DISK_ENTRY* entry;
    AK_DISK_HANDLE_BUCKET* bucket;
    AK_DISK_ID id;

    if (handle == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    if (out_entry == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    *out_entry = NULL;

    id = AkDiskDecodeHandle(handle);
    if (id == 0ull) {
        return AK_STATUS_NOT_FOUND;
    }

    AkDiskHandleTableEnsureInit();

    bucket = AkDiskHandleBucketForId(id);
    AcquireSRWLockShared(&bucket->Lock);

    entry = bucket->Head;
    while ((entry != NULL) && (entry->Id != id)) {
        entry = entry->HashNext;
    }

    if ((entry == NULL) || (InterlockedCompareExchange(&entry->Retired, 0, 0) != 0)) {
        ReleaseSRWLockShared(&bucket->Lock);
        return AK_STATUS_NOT_FOUND;
    }

    /* pin 与 retire 都在 bucket 锁内完成：retire 之后不会再出现新的 pin。
       盘 entry 自己持有 session 引用，所以这里不需要再碰 session 的计数。 */
    (void)InterlockedIncrement(&entry->Refs);

    ReleaseSRWLockShared(&bucket->Lock);

    *out_entry = entry;
    return AK_STATUS_SUCCESS;
}

VOID AkDiskUnpin(
    AK_DISK_ENTRY* entry)
{
    if (entry == NULL) {
        return;
    }

    if (InterlockedDecrement(&entry->Refs) == 0) {
        AkDiskFreeEntry(entry);
    }
}

VOID AkDiskRetireEntry(
    AK_DISK_ENTRY* entry)
{
    AK_DISK_HANDLE_BUCKET* bucket;
    AK_DISK_ENTRY** link;
    AK_SESSION* session;
    BOOLEAN first_retire;

    if (entry == NULL) {
        return;
    }

    session = entry->Session;
    first_retire = FALSE;

    bucket = AkDiskHandleBucketForId(entry->Id);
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

    /* 只有第一次 retire 才允许摘链表和归还句柄表引用。重复 retire 必须完全
       无副作用：否则同一个 entry 会被 unregister 两次并多减一次 Refs，最终
       在仍有 pin 时提前释放对象。 */
    if (!first_retire) {
        return;
    }

    /* 会话链表摘除在 bucket 锁之外做：锁顺序是 bucket -> Session.Lock，
       不能反过来嵌套。 */
    AkSessionUnregisterDiskEntry(session, entry);

    if (InterlockedDecrement(&entry->Refs) == 0) {
        AkDiskFreeEntry(entry);
    }
}
