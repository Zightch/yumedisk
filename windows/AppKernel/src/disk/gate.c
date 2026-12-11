#include "disk/disk.h"

void AkDiskGateInitialize(
    AK_DISK* disk)
{
    if (disk == NULL) {
        return;
    }

    InitializeSRWLock(&disk->GateLock);
    InitializeConditionVariable(&disk->GateCond);
    AkAtomicSet(&disk->GateClosed, 0);
    AkAtomicSet(&disk->ActiveCallbacks, 0);
}

BOOLEAN AkDiskGateEnter(
    AK_DISK* disk)
{
    BOOLEAN entered;

    if (disk == NULL) {
        return FALSE;
    }

    AcquireSRWLockShared(&disk->GateLock);
    if (AkAtomicRead(&disk->GateClosed) != 0) {
        ReleaseSRWLockShared(&disk->GateLock);
        return FALSE;
    }
    (void)InterlockedIncrement(&disk->ActiveCallbacks);
    ReleaseSRWLockShared(&disk->GateLock);
    entered = TRUE;
    return entered;
}

BOOLEAN AkDiskGateEnterMustRun(
    AK_DISK* disk)
{
    if (disk == NULL) {
        return FALSE;
    }

    AcquireSRWLockShared(&disk->GateLock);
    (void)InterlockedIncrement(&disk->ActiveCallbacks);
    ReleaseSRWLockShared(&disk->GateLock);
    return TRUE;
}

void AkDiskGateLeave(
    AK_DISK* disk)
{
    LONG remaining;

    if (disk == NULL) {
        return;
    }

    AcquireSRWLockShared(&disk->GateLock);
    remaining = InterlockedDecrement(&disk->ActiveCallbacks);
    if ((remaining == 0) && (AkAtomicRead(&disk->GateClosed) != 0)) {
        WakeAllConditionVariable(&disk->GateCond);
    }
    ReleaseSRWLockShared(&disk->GateLock);
}

void AkDiskGateClose(
    AK_DISK* disk)
{
    if (disk == NULL) {
        return;
    }

    AcquireSRWLockExclusive(&disk->GateLock);
    AkAtomicSet(&disk->GateClosed, 1);
    ReleaseSRWLockExclusive(&disk->GateLock);
}

void AkDiskGateWaitEmpty(
    AK_DISK* disk)
{
    if (disk == NULL) {
        return;
    }

    AcquireSRWLockExclusive(&disk->GateLock);
    while (AkAtomicRead(&disk->ActiveCallbacks) != 0) {
        (void)SleepConditionVariableSRW(
            &disk->GateCond,
            &disk->GateLock,
            INFINITE,
            0u);
    }
    ReleaseSRWLockExclusive(&disk->GateLock);
}

UINT32 AkDiskGateActive(
    AK_DISK* disk)
{
    if (disk == NULL) {
        return 0u;
    }
    return (UINT32)AkAtomicRead(&disk->ActiveCallbacks);
}
