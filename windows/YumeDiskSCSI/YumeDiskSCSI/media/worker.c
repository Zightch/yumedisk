#include "media.h"

#include "..\\core\\memory.h"
#include "..\\core\\protocol.h"

/* A direct media SRB cannot use an unlocked file-backed view from HwStartIo:
   touching a pageable page there would fault at DISPATCH_LEVEL. Large files
   therefore keep the section pageable and route the copy through this
   PASSIVE_LEVEL worker. Small files still have the whole view locked and are
   served inline by DiskMediaTryServe below. */

static
VOID
DiskMediaCompleteRequest(
    _In_ PDEVICE_CONTEXT Extension,
    _Inout_ PYUME_MEDIA_REQUEST Request,
    _In_ NTSTATUS Status,
    _In_ ULONG Completed
)
{
    PYUME_DISK disk;
    KIRQL oldIrql;

    disk = &Extension->Disk[Request->TargetId];
    if (Request->WriteCounted) {
        KeAcquireSpinLock(&disk->Queue.WriteQueueLock, &oldIrql);
        if (disk->Queue.DirectWriteInFlight != 0) {
            disk->Queue.DirectWriteInFlight--;
        }
        KeReleaseSpinLock(&disk->Queue.WriteQueueLock, oldIrql);
    }
    ExReleaseRundownProtection(&disk->MediaRundown);
    DiskCompleteScsiSrb(Extension, Request->Srb, Status, Completed);
    DiskFree(Request);
}

static
VOID
DiskDrainMediaQueue(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ NTSTATUS Status
)
{
    for (;;) {
        KIRQL oldIrql;
        PLIST_ENTRY entry;

        KeAcquireSpinLock(&Extension->MediaQueueLock, &oldIrql);
        if (IsListEmpty(&Extension->MediaQueue)) {
            KeResetEvent(&Extension->MediaQueueEvent);
            KeReleaseSpinLock(&Extension->MediaQueueLock, oldIrql);
            break;
        }
        entry = RemoveHeadList(&Extension->MediaQueue);
        KeReleaseSpinLock(&Extension->MediaQueueLock, oldIrql);
        DiskMediaCompleteRequest(
            Extension,
            CONTAINING_RECORD(entry, YUME_MEDIA_REQUEST, Link),
            Status,
            0u);
    }
}

static
VOID
DiskMediaWorkerThread(
    _In_ PVOID Context
)
{
    PDEVICE_CONTEXT extension;

    extension = (PDEVICE_CONTEXT)Context;
    for (;;) {
        KeWaitForSingleObject(
            &extension->MediaQueueEvent,
            Executive,
            KernelMode,
            FALSE,
            NULL);

        if (InterlockedCompareExchange(&extension->MediaStop, 0, 0) != 0) {
            DiskDrainMediaQueue(extension, STATUS_CANCELLED);
            break;
        }

        for (;;) {
            KIRQL oldIrql;
            PLIST_ENTRY entry;
            PYUME_MEDIA_REQUEST request;
            PYUME_DISK disk;
            YUME_MEDIA_RESULT result;
            NTSTATUS status;
            ULONG completed;

            KeAcquireSpinLock(&extension->MediaQueueLock, &oldIrql);
            if (IsListEmpty(&extension->MediaQueue)) {
                KeResetEvent(&extension->MediaQueueEvent);
                KeReleaseSpinLock(&extension->MediaQueueLock, oldIrql);
                break;
            }
            entry = RemoveHeadList(&extension->MediaQueue);
            KeReleaseSpinLock(&extension->MediaQueueLock, oldIrql);

            request = CONTAINING_RECORD(entry, YUME_MEDIA_REQUEST, Link);
            disk = &extension->Disk[request->TargetId];
            status = STATUS_DEVICE_NOT_CONNECTED;
            completed = 0u;

            if (DiskInstanceIsCurrent(disk, request->Instance) &&
                disk->Present &&
                disk->Configured &&
                !disk->Removing) {
                result = DiskMediaTransferLocked(
                    disk,
                    request->Lba,
                    request->DataLength,
                    (PUCHAR)request->Srb->DataBuffer,
                    request->Write);
                switch (result) {
                case YumeMediaServed:
                    status = STATUS_SUCCESS;
                    completed = request->DataLength;
                    break;
                case YumeMediaOutOfRange:
                    status = STATUS_INVALID_PARAMETER;
                    break;
                default:
                    status = STATUS_DEVICE_NOT_CONNECTED;
                    break;
                }
            }

            DiskMediaCompleteRequest(extension, request, status, completed);
        }
    }

    PsTerminateSystemThread(STATUS_SUCCESS);
}

BOOLEAN
DiskMediaTryServe(
    _In_ PVOID DeviceExtension,
    _In_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ UCHAR TargetId,
    _In_ UINT64 Lba,
    _In_ ULONG DataLength,
    _In_ BOOLEAN Write
)
{
    PDEVICE_CONTEXT extension;
    PYUME_DISK disk;
    YUME_MEDIA_RESULT result;
    NTSTATUS status;
    ULONG completed;
    BOOLEAN counted;
    BOOLEAN pageable;
    KIRQL oldIrql;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (TargetId >= extension->MaxTargets ||
        DataLength > YUMEDISK_MEDIA_DIRECT_MAX_BYTES) {
        return FALSE;
    }

    disk = &extension->Disk[TargetId];
    if (!ExAcquireRundownProtection(&disk->MediaRundown)) {
        return FALSE;
    }

    counted = FALSE;
    if (Write) {
        KeAcquireSpinLock(&disk->Queue.WriteQueueLock, &oldIrql);
        if (DiskIsEjectPending(disk) ||
            disk->Removing ||
            !disk->Present ||
            !disk->Configured) {
            KeReleaseSpinLock(&disk->Queue.WriteQueueLock, oldIrql);
            ExReleaseRundownProtection(&disk->MediaRundown);
            return FALSE;
        }
        disk->Queue.DirectWriteInFlight++;
        counted = TRUE;
        KeReleaseSpinLock(&disk->Queue.WriteQueueLock, oldIrql);
    }

    KeAcquireSpinLock(&disk->BufferLock, &oldIrql);
    pageable = (disk->MediaBase != NULL && disk->MediaMdlCount == 0);
    KeReleaseSpinLock(&disk->BufferLock, oldIrql);

    if (pageable) {
        PYUME_MEDIA_REQUEST request;

        if (extension->MediaThreadObject == NULL) {
            goto fallback;
        }
        request = (PYUME_MEDIA_REQUEST)DiskAlloc(sizeof(*request));
        if (request == NULL) {
            goto fallback;
        }
        RtlZeroMemory(request, sizeof(*request));
        request->DeviceExtension = DeviceExtension;
        request->Srb = Srb;
        request->TargetId = TargetId;
        request->Write = Write;
        request->WriteCounted = counted;
        request->Instance = DiskSnapshotInstance(disk);
        request->Lba = Lba;
        request->DataLength = DataLength;

        KeAcquireSpinLock(&extension->MediaQueueLock, &oldIrql);
        InsertTailList(&extension->MediaQueue, &request->Link);
        KeReleaseSpinLock(&extension->MediaQueueLock, oldIrql);
        KeSetEvent(&extension->MediaQueueEvent, IO_NO_INCREMENT, FALSE);
        return TRUE;
    }

    result = DiskMediaTransferLocked(disk, Lba, DataLength, (PUCHAR)Srb->DataBuffer, Write);

    if (counted) {
        KeAcquireSpinLock(&disk->Queue.WriteQueueLock, &oldIrql);
        disk->Queue.DirectWriteInFlight--;
        KeReleaseSpinLock(&disk->Queue.WriteQueueLock, oldIrql);
    }
    ExReleaseRundownProtection(&disk->MediaRundown);

    switch (result) {
    case YumeMediaServed:
        status = STATUS_SUCCESS;
        completed = DataLength;
        break;
    case YumeMediaOutOfRange:
        status = STATUS_INVALID_PARAMETER;
        completed = 0;
        break;
    default:
        return FALSE;
    }

    DiskCompleteScsiSrb(extension, Srb, status, completed);
    return TRUE;

fallback:
    if (counted) {
        KeAcquireSpinLock(&disk->Queue.WriteQueueLock, &oldIrql);
        disk->Queue.DirectWriteInFlight--;
        KeReleaseSpinLock(&disk->Queue.WriteQueueLock, oldIrql);
    }
    ExReleaseRundownProtection(&disk->MediaRundown);
    return FALSE;
}

VOID
DiskInitializeMediaWorker(
    _In_ PVOID DeviceExtension
)
{
    PDEVICE_CONTEXT extension;
    NTSTATUS status;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    KeInitializeSpinLock(&extension->MediaQueueLock);
    InitializeListHead(&extension->MediaQueue);
    KeInitializeEvent(&extension->MediaQueueEvent, NotificationEvent, FALSE);
    extension->MediaStop = 0;
    extension->MediaThreadHandle = NULL;
    extension->MediaThreadObject = NULL;

    status = PsCreateSystemThread(
        &extension->MediaThreadHandle,
        THREAD_ALL_ACCESS,
        NULL,
        NULL,
        NULL,
        DiskMediaWorkerThread,
        extension);
    if (!NT_SUCCESS(status)) {
        extension->MediaThreadHandle = NULL;
        return;
    }

    (VOID)ObReferenceObjectByHandle(
        extension->MediaThreadHandle,
        THREAD_ALL_ACCESS,
        NULL,
        KernelMode,
        &extension->MediaThreadObject,
        NULL);
}

VOID
DiskShutdownMediaWorker(
    _In_ PVOID DeviceExtension
)
{
    PDEVICE_CONTEXT extension;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    InterlockedExchange(&extension->MediaStop, 1);
    KeSetEvent(&extension->MediaQueueEvent, IO_NO_INCREMENT, FALSE);

    if (extension->MediaThreadObject != NULL) {
        KeWaitForSingleObject(
            extension->MediaThreadObject,
            Executive,
            KernelMode,
            FALSE,
            NULL);
        ObDereferenceObject(extension->MediaThreadObject);
        extension->MediaThreadObject = NULL;
    }
    if (extension->MediaThreadHandle != NULL) {
        ZwClose(extension->MediaThreadHandle);
        extension->MediaThreadHandle = NULL;
    }

    DiskDrainMediaQueue(extension, STATUS_CANCELLED);
}
