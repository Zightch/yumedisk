#include "disk/disk.h"

void AkDiskGateInitialize(AK_DISK* disk)
{
    InitializeSRWLock(&disk->GateLock);
    InitializeConditionVariable(&disk->GateCond);
    disk->GateClosed = FALSE;
    disk->ActiveCallbacks = 0;
}

BOOLEAN AkDiskGateEnter(AK_DISK* disk)
{
    BOOLEAN admitted;
    AcquireSRWLockShared(&disk->GateLock);
    admitted = !disk->GateClosed;
    if (admitted) {
        (void)InterlockedIncrement(&disk->ActiveCallbacks);
    }
    ReleaseSRWLockShared(&disk->GateLock);
    return admitted;
}

/* 归还资源和写终态都发生在 worker 退出前。排空之后只有拆除方可发 DeviceRemoved。 */
void AkDiskGateEnterMustRun(AK_DISK* disk)
{
    (void)InterlockedIncrement(&disk->ActiveCallbacks);
}

void AkDiskGateLeave(AK_DISK* disk)
{
    AcquireSRWLockShared(&disk->GateLock);
    if (InterlockedDecrement(&disk->ActiveCallbacks) == 0 && disk->GateClosed) {
        WakeAllConditionVariable(&disk->GateCond);
    }
    ReleaseSRWLockShared(&disk->GateLock);
}

void AkDiskGateClose(AK_DISK* disk)
{
    AcquireSRWLockExclusive(&disk->GateLock);
    disk->GateClosed = TRUE;
    ReleaseSRWLockExclusive(&disk->GateLock);
}

void AkDiskGateWaitEmpty(AK_DISK* disk)
{
    AcquireSRWLockExclusive(&disk->GateLock);
    while (AkAtomicRead(&disk->ActiveCallbacks) != 0) {
        (void)SleepConditionVariableSRW(&disk->GateCond, &disk->GateLock, INFINITE, 0);
    }
    ReleaseSRWLockExclusive(&disk->GateLock);
}

UINT32 AkDiskGateActive(AK_DISK* disk)
{
    return (UINT32)AkAtomicRead(&disk->ActiveCallbacks);
}
