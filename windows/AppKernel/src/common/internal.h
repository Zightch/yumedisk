#pragma once

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "appkernel.h"
#include "yumedisk_proto.h"

#define AK_MAX_SESSIONS 64u
#define AK_MAX_DISKS 1024u
#define AK_MAX_WORKERS 256u

#define AK_HEARTBEAT_INTERVAL_MS 1000u
#define AK_CONTROL_RETRY_DELAY_MS 10u
#define AK_CONTROL_RETRY_MAX_DELAY_MS 100u

/* Slot-engine tuning. These are internal by model: read/write batch AIMD uses
   a 10 ms flush window and a 10 ms grow cooldown; an idle worker backs off to
   at most 100 ms before posting again. */
#define AK_SLOT_POLL_MS 10u
#define AK_SLOT_IDLE_POLL_MAX_MS 100u
/* 最近这段时间内出现过读事件：空批完成后立刻重投，不等退避，保证 Q1
   的下一笔读不用等一个睡眠窗口；超过这个窗口才按空闲退避。 */
#define AK_READ_RECENT_EVENT_MS 250u
#define AK_SLOT_FLUSH_INTERVAL_MS 10u
#define AK_SLOT_GROW_COOLDOWN_MS 10u

#define AK_SMALL_WRITE_SLOT_BYTES (64u * 1024u)
#define AK_INITIAL_BATCH_ACTIVE_SLOTS 8u

#define AK_LOG_INFO 1
#define AK_LOG_ERROR 3

typedef struct AK_OBJECT_HEADER {
    volatile LONG RefCount;
    volatile LONG Retired;
    UINT32 Type;
    void (*Destroy)(struct AK_OBJECT_HEADER*);
} AK_OBJECT_HEADER;

static __inline void AkObjectAddRef(AK_OBJECT_HEADER* object)
{
    (void)InterlockedIncrement(&object->RefCount);
}

static __inline void AkObjectRelease(AK_OBJECT_HEADER* object)
{
    if (object == NULL) {
        return;
    }
    if (InterlockedDecrement(&object->RefCount) == 0) {
        object->Destroy(object);
    }
}

void* AkAllocZero(size_t size);
void AkFree(void* memory);

AK_STATUS AkStatusFromWin32(DWORD error);
BOOLEAN AkStatusIsRetryable(AK_STATUS status);
BOOLEAN AkStatusIsParameterError(AK_STATUS status);

void AkLogWrite(AK_LOG_FN log_fn, void* log_ctx, INT level, const char* format, ...);
UINT64 AkTickMs(void);
void AkDelayMs(DWORD milliseconds);

static __inline UINT32 AkCeilDivU32(UINT32 value, UINT32 divisor)
{
    if (divisor == 0u) {
        return 0u;
    }
    return (value + divisor - 1u) / divisor;
}

static __inline LONG AkAtomicRead(const volatile LONG* value)
{
    return InterlockedCompareExchange((volatile LONG*)value, 0, 0);
}

static __inline LONG AkAtomicSet(volatile LONG* target, LONG value)
{
    return InterlockedExchange(target, value);
}

static __inline LONG AkAtomicCas(volatile LONG* target, LONG desired, LONG expected)
{
    return InterlockedCompareExchange(target, desired, expected);
}

static __inline UINT64 AkAtomicRead64(const volatile LONG64* value)
{
    return (UINT64)InterlockedCompareExchange64((volatile LONG64*)value, 0, 0);
}

static __inline LONG64 AkAtomicSet64(volatile LONG64* target, LONG64 value)
{
    return InterlockedExchange64(target, value);
}
