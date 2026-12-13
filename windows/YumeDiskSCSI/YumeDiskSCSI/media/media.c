/*++
    media/media.c - 页路径的 section 视图。

    契约：
      - ConfigureUnit 在 PASSIVE 上映射 section，校验视图大小不小于
        DiskSizeBytes，按 1 GiB 一段建 MDL 数组，逐段 MmProbeAndLockPages；
        段数组允许超过 4 GiB 的磁盘；
      - StartIo 只做：锁内取得 rundown 并快照视图，锁外按 offset 选段
        （一笔 I/O 可跨段）拷贝，当场完成；没有媒体 worker、没有每 I/O MDL；
      - 拆除时先关门，再 ExWaitForRundownProtectionRelease，最后逐段解锁/
        释放 MDL、释放段数组并解映射。
--*/

#include "../core/defs.h"

NTSTATUS
YdMediaMapView(
    _Inout_ YD_UNIT *Unit,
    _In_ PVOID Section,
    _In_ ULONG64 Size,
    _Out_ YD_VIEW *View)
{
    PVOID base = NULL;
    SIZE_T viewSize = (SIZE_T)Size;
    NTSTATUS status;
    PYD_VIEW_SEGMENT segments = NULL;
    ULONG segmentCount;
    ULONG64 count64;
    ULONG index;

    UNREFERENCED_PARAMETER(Unit);

    RtlZeroMemory(View, sizeof(*View));

    if ((Section == NULL) || (Size == 0)) {
        return STATUS_INVALID_PARAMETER;
    }

    __try {
        status = MmMapViewInSystemSpace(Section, &base, &viewSize);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        status = GetExceptionCode();
        base = NULL;
    }

    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* 视图必须覆盖整个磁盘；不足时解映射并失败。 */
    if ((ULONG64)viewSize < Size) {
        MmUnmapViewInSystemSpace(base);
        return STATUS_INVALID_PARAMETER;
    }

    count64 = (Size / YD_VIEW_SEGMENT_SIZE) +
              (((Size % YD_VIEW_SEGMENT_SIZE) != 0) ? 1 : 0);
    if ((count64 == 0) || (count64 > YD_VIEW_SEGMENT_MAX)) {
        MmUnmapViewInSystemSpace(base);
        return STATUS_INVALID_PARAMETER;
    }
    segmentCount = (ULONG)count64;

    segments = (PYD_VIEW_SEGMENT)YdAlloc(
        (SIZE_T)segmentCount * sizeof(YD_VIEW_SEGMENT), YD_TAG_VIEW);
    if (segments == NULL) {
        MmUnmapViewInSystemSpace(base);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(segments, (SIZE_T)segmentCount * sizeof(YD_VIEW_SEGMENT));

    View->Base = (ULONG64)(ULONG_PTR)base;
    View->Size = (ULONG64)viewSize;
    View->SegmentCount = segmentCount;
    View->Segments = segments;

    for (index = 0; index < segmentCount; index++) {
        ULONG64 offset = (ULONG64)index * (ULONG64)YD_VIEW_SEGMENT_SIZE;
        ULONG64 length = Size - offset;
        PMDL mdl;
        PVOID va;
        BOOLEAN locked = FALSE;

        if (length > (ULONG64)YD_VIEW_SEGMENT_SIZE) {
            length = (ULONG64)YD_VIEW_SEGMENT_SIZE;
        }

        mdl = IoAllocateMdl((PVOID)((PUCHAR)base + (SIZE_T)offset),
                            (ULONG)length,
                            FALSE,
                            FALSE,
                            NULL);
        if (mdl == NULL) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            goto fail;
        }

        __try {
            MmProbeAndLockPages(mdl, KernelMode, IoModifyAccess);
            locked = TRUE;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            locked = FALSE;
        }

        if (!locked) {
            IoFreeMdl(mdl);
            status = STATUS_INVALID_ADDRESS;
            goto fail;
        }

        va = MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority);
        if (va == NULL) {
            MmUnlockPages(mdl);
            IoFreeMdl(mdl);
            status = STATUS_INSUFFICIENT_RESOURCES;
            goto fail;
        }

        segments[index].Mdl = mdl;
        segments[index].Va = va;
        segments[index].Length = length;
    }

    return STATUS_SUCCESS;

fail:
    YdMediaUnmapView(View);
    return status;
}

VOID
YdMediaUnmapView(
    _Inout_ YD_VIEW *View)
{
    ULONG index;

    if (View->Segments != NULL) {
        for (index = 0; index < View->SegmentCount; index++) {
            if (View->Segments[index].Mdl != NULL) {
                MmUnlockPages(View->Segments[index].Mdl);
                IoFreeMdl(View->Segments[index].Mdl);
                View->Segments[index].Mdl = NULL;
                View->Segments[index].Va = NULL;
            }
        }
        YdFree(View->Segments);
        View->Segments = NULL;
    }

    if (View->Base != 0) {
        MmUnmapViewInSystemSpace((PVOID)(ULONG_PTR)View->Base);
        View->Base = 0;
    }

    View->Size = 0;
    View->SegmentCount = 0;
}

/* StartIo 的页路径：锁内准入 + rundown + 快照，锁外按段拷贝。
   一笔 I/O 可能跨段；段数组在 rundown 保护期内保持有效。
   返回 NTSTATUS；调用方把 MEDIA_WRITE_PROTECTED / DEVICE_BUSY 映射成 sense。 */
NTSTATUS
YdPageTransfer(
    _Inout_ YD_UNIT *Unit,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ ULONG64 Offset,
    _In_ ULONG Length,
    _In_ BOOLEAN IsWrite)
{
    YD_VIEW view;
    KIRQL oldIrql;
    NTSTATUS status = STATUS_SUCCESS;
    BOOLEAN rundown = FALSE;
    BOOLEAN pageWrite = FALSE;

    RtlZeroMemory(&view, sizeof(view));

    if ((Length == 0) || (Srb->DataBuffer == NULL)) {
        return STATUS_INVALID_PARAMETER;
    }

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);

    if ((Unit->State != YdUnitReady) || (Unit->Mode != YdPathPage)) {
        status = STATUS_DEVICE_NOT_READY;
    } else if (IsWrite && Unit->ReadOnly) {
        status = STATUS_MEDIA_WRITE_PROTECTED;
    } else if (IsWrite && Unit->EjectPending) {
        /* 安全弹出期间的新写：ABORTED COMMAND，不回退槽路径。 */
        status = STATUS_DEVICE_BUSY;
    } else if ((Unit->View.Segments == NULL) ||
               (Unit->View.SegmentCount == 0) ||
               (Offset > Unit->DiskSizeBytes) ||
               ((ULONG64)Length > Unit->DiskSizeBytes - Offset)) {
        status = STATUS_DEVICE_NOT_READY;
    } else if (!ExAcquireRundownProtection(&Unit->Rundown)) {
        status = STATUS_DEVICE_NOT_READY;
    } else {
        rundown = TRUE;
        view = Unit->View;
        if (IsWrite) {
            /* 只有页写进入 flush 谓词；页读不阻塞 flush。 */
            Unit->PageWrites++;
            pageWrite = TRUE;
        }
    }

    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    if (NT_SUCCESS(status)) {
        ULONG64 position = Offset;
        ULONG remaining = Length;
        PUCHAR buffer = (PUCHAR)Srb->DataBuffer;

        __try {
            while (remaining != 0) {
                ULONG64 index64 = position / (ULONG64)YD_VIEW_SEGMENT_SIZE;
                ULONG64 segmentOffset = position % (ULONG64)YD_VIEW_SEGMENT_SIZE;
                ULONG index;
                ULONG chunk;

                if (index64 >= (ULONG64)view.SegmentCount) {
                    status = STATUS_INVALID_PARAMETER;
                    break;
                }
                index = (ULONG)index64;

                if (segmentOffset >= view.Segments[index].Length) {
                    status = STATUS_INVALID_PARAMETER;
                    break;
                }

                chunk = (ULONG)(view.Segments[index].Length - segmentOffset);
                if (chunk > remaining) {
                    chunk = remaining;
                }

                if (IsWrite) {
                    RtlCopyMemory((PUCHAR)view.Segments[index].Va +
                                      (SIZE_T)segmentOffset,
                                  buffer,
                                  chunk);
                } else {
                    RtlCopyMemory(buffer,
                                  (PUCHAR)view.Segments[index].Va +
                                      (SIZE_T)segmentOffset,
                                  chunk);
                }

                position += chunk;
                buffer += chunk;
                remaining -= chunk;
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            status = STATUS_IO_DEVICE_ERROR;
        }
    }

    if (rundown) {
        if (pageWrite) {
            KeAcquireSpinLock(&Unit->Lock, &oldIrql);
            if (Unit->PageWrites > 0) {
                Unit->PageWrites--;
            }
            KeReleaseSpinLock(&Unit->Lock, oldIrql);
        }

        ExReleaseRundownProtection(&Unit->Rundown);
        YdUnitSignalProgress(Unit);
    }

    return status;
}
