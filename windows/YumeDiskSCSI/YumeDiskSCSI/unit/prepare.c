/*++
    unit/prepare.c - ConfigureUnit 之后的两段握手：PrepareReady。

    ConfigureUnit 只把单元推进到 Preparing，不发总线变化。HwInitialize 创建的
    常驻 worker 收到请求后向 KMDF 总线发一条可挂起的 IOCTL_YUMEDISK_PREPARE_READY；
    KMDF 在发布盘行 Ready 之后完成它。成功时单元进入 Ready 并发总线变化；
    失败/取消时单元进入 Terminated，不暴露。一次发送失败就是终态：不补发失败
    通知、不重试。Preparing 期间到达的系统移除不再记录额外标志，移除路径直接等
    PrepareDoneEvent 看结果。

    线程不持有 adapter 的生命周期：适配器停止时置 PrepareStop、唤醒等待并等
    PrepareExited；线程看到停止标志后不再访问单元。挂起 IRP 的完成上下文自持有
    （线程 + IRP 各一个引用），线程先走时由完成例程释放，不引用 adapter。

    IRP 用 IoAllocateIrp 自建，不用 IoBuildDeviceIoControlRequest：后者把 IRP
    挂到当前线程的 IRP 链表，线程退出时 I/O 管理器会取消挂起 IRP；而这里线程
    在适配器停止时必须先退出，IRP 由完成例程收尾。
--*/

#include "../core/defs.h"

typedef struct _YD_PREPARE_WAIT {
    KEVENT Done;                    /* NotificationEvent */
    IO_STATUS_BLOCK Iosb;
    YUMEDISK_PREPARE_READY Request; /* IRP 的 METHOD_BUFFERED 输入，随上下文存活 */
    PFILE_OBJECT FileObject;        /* IRP 挂起期间保持总线设备存活 */
    volatile LONG Refs;             /* 线程 + IRP */
} YD_PREPARE_WAIT;

static
VOID
YdPrepareWaitRelease(
    _Inout_ YD_PREPARE_WAIT *Wait)
{
    if (InterlockedDecrement(&Wait->Refs) == 0) {
        YdFree(Wait);
    }
}

static
NTSTATUS
YdPrepareIoComplete(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp,
    _In_ PVOID Context)
{
    YD_PREPARE_WAIT *wait = (YD_PREPARE_WAIT *)Context;

    UNREFERENCED_PARAMETER(DeviceObject);

    wait->Iosb = Irp->IoStatus;
    if (wait->FileObject != NULL) {
        ObDereferenceObject(wait->FileObject);
        wait->FileObject = NULL;
    }
    KeSetEvent(&wait->Done, IO_NO_INCREMENT, FALSE);
    YdPrepareWaitRelease(wait);

    /* 完成例程接管 IRP：释放后不再继续完成栈。 */
    IoFreeIrp(Irp);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

/* 发 PrepareReady 请求；适配器停止时返回 CANCELLED。一次失败就是终态：
   不补发失败通知、不重试。PASSIVE。 */
static
NTSTATUS
YdPrepareSend(
    _In_ YD_ADAPTER *Adapter)
{
    PWSTR links = NULL;
    PWSTR current;
    PVOID fdo = NULL;
    PVOID pdo = NULL;
    PVOID lower = NULL;
    NTSTATUS status;
    NTSTATUS lastStatus = STATUS_DEVICE_NOT_READY;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    StorPortGetDeviceObjects(Adapter, &fdo, &pdo, &lower);
    if ((fdo == NULL) || (pdo == NULL)) {
        return STATUS_DEVICE_NOT_READY;
    }

    status = IoGetDeviceInterfaces(&GUID_YUMEDISK_BUS, NULL, 0, &links);
    if (!NT_SUCCESS(status) || (links == NULL)) {
        return NT_SUCCESS(status) ? STATUS_DEVICE_NOT_READY : status;
    }

    for (current = links; *current != L'\0'; ) {
        UNICODE_STRING name;
        PFILE_OBJECT fileObject = NULL;
        PDEVICE_OBJECT busDevice = NULL;
        YD_PREPARE_WAIT *wait;
        KEVENT *objects[2];
        PIO_STACK_LOCATION stack;
        PIRP irp;

        RtlInitUnicodeString(&name, current);
        current += (name.Length / sizeof(WCHAR)) + 1;

        if (!NT_SUCCESS(IoGetDeviceObjectPointer(&name,
                                                 FILE_READ_ATTRIBUTES,
                                                 &fileObject,
                                                 &busDevice)) ||
            (fileObject == NULL) ||
            (busDevice == NULL)) {
            continue;
        }

        wait = (YD_PREPARE_WAIT *)YdAlloc(sizeof(*wait), YD_TAG_PREPARE);
        if (wait == NULL) {
            ObDereferenceObject(fileObject);
            lastStatus = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }

        RtlZeroMemory(wait, sizeof(*wait));
        KeInitializeEvent(&wait->Done, NotificationEvent, FALSE);
        wait->Refs = 2;
        wait->FileObject = fileObject;
        wait->Request.Size = sizeof(wait->Request);
        wait->Request.Flags = 0;
        wait->Request.AdapterFdo = (ULONGLONG)(ULONG_PTR)fdo;
        wait->Request.PhysicalPdo = (ULONGLONG)(ULONG_PTR)pdo;

        irp = IoAllocateIrp(busDevice->StackSize, FALSE);
        if (irp == NULL) {
            ObDereferenceObject(fileObject);
            YdFree(wait);
            lastStatus = STATUS_INSUFFICIENT_RESOURCES;
            continue;
        }

        /*
         * 按 METHOD_BUFFERED 设备控制请求手工装配：输入缓冲直接指向 wait 的
         * 非分页请求体，IRP 不关联线程。
         */
        irp->RequestorMode = KernelMode;
        irp->Flags = IRP_BUFFERED_IO;
        irp->AssociatedIrp.SystemBuffer = &wait->Request;
        irp->UserBuffer = NULL;
        irp->UserIosb = NULL;
        irp->UserEvent = NULL;

        stack = IoGetNextIrpStackLocation(irp);
        stack->MajorFunction = IRP_MJ_DEVICE_CONTROL;
        stack->Parameters.DeviceIoControl.OutputBufferLength = 0;
        stack->Parameters.DeviceIoControl.InputBufferLength =
            sizeof(wait->Request);
        stack->Parameters.DeviceIoControl.IoControlCode =
            IOCTL_YUMEDISK_PREPARE_READY;
        stack->Parameters.DeviceIoControl.Type3InputBuffer = NULL;

        /* 完成例程释放 IRP；不再走 I/O 管理器的完成收尾。 */
        IoSetCompletionRoutine(irp,
                               YdPrepareIoComplete,
                               wait,
                               TRUE,
                               TRUE,
                               TRUE);
        (VOID)IoCallDriver(busDevice, irp);

        objects[0] = &wait->Done;
        objects[1] = &Adapter->PrepareStopEvent;
        (VOID)KeWaitForMultipleObjects(2,
                                       (PVOID *)objects,
                                       WaitAny,
                                       Executive,
                                       KernelMode,
                                       FALSE,
                                       NULL,
                                       NULL);

        if (Adapter->PrepareStop != 0) {
            /* 线程先走：只释放线程引用，IRP 完成例程释放另一个。 */
            YdPrepareWaitRelease(wait);
            ExFreePool(links);
            return STATUS_CANCELLED;
        }

        status = wait->Iosb.Status;
        YdPrepareWaitRelease(wait);

        /* 这个总线接口没有本盘行：换下一个接口。 */
        if (status == STATUS_NOT_FOUND) {
            lastStatus = status;
            continue;
        }

        ExFreePool(links);
        return status;
    }

    ExFreePool(links);
    return lastStatus;
}

/* 执行一次 PrepareReady：发请求、按结果推进单元、解除等待。PASSIVE。 */
static
VOID
YdPrepareRun(
    _Inout_ YD_ADAPTER *Adapter)
{
    YD_UNIT *unit = &Adapter->Unit;
    NTSTATUS status;
    BOOLEAN ready = FALSE;
    KIRQL oldIrql;
    LIST_ENTRY doneReadBatches;
    LIST_ENTRY doneReadJobs;
    LIST_ENTRY doneWriteBatches;
    LIST_ENTRY doneWriteJobs;

    InitializeListHead(&doneReadBatches);
    InitializeListHead(&doneReadJobs);
    InitializeListHead(&doneWriteBatches);
    InitializeListHead(&doneWriteJobs);

    status = YdPrepareSend(Adapter);

    if (Adapter->PrepareStop != 0) {
        /* 适配器停止：不访问单元。 */
        return;
    }

    /*
     * 一次发送失败就是确定结果：不补发失败通知、不重试、不等待。单元按
     * Terminated 收尾，建盘线程靠 KMDF 的关闭/回滚/child 消失唤醒收口。
     */

    KeAcquireSpinLock(&unit->Lock, &oldIrql);
    if (unit->State == YdUnitPreparing) {
        if (NT_SUCCESS(status)) {
            unit->State = YdUnitReady;
            ready = TRUE;
        } else {
            /*
             * 失败/取消：不暴露单元，等创建方回滚或 PnP 移除收尾。数据面在
             * Preparing 期间已接收但未填槽的批不能留到拆除：这里按 CANCELLED
             * 退休，完成回调在锁外执行。
             */
            unit->State = YdUnitTerminated;
            unit->MediaPresent = FALSE;
            YdReadSweepLocked(unit,
                              STATUS_CANCELLED,
                              &doneReadBatches,
                              &doneReadJobs);
            YdWriteSweepLocked(unit,
                               STATUS_CANCELLED,
                               &doneWriteBatches,
                               &doneWriteJobs);
        }
    }
    /* 否则 RemoveUnit/拆除已经接管：结果只用于解除等待。 */
    KeReleaseSpinLock(&unit->Lock, oldIrql);

    YdReadCompleteRetired(&doneReadBatches);
    YdReadCompleteJobs(&doneReadJobs);
    YdWriteCompleteBatches(&doneWriteBatches);
    YdWriteCompleteJobs(&doneWriteJobs);

    /*
     * 成功先发总线变化，再 signal PrepareDoneEvent，保证等结果的移除看到
     * Ready。复查和总线变化必须与拆除互斥：拆除路径（RemoveUnit/Detach/PnP）
     * 在 LifecycleMutex 里把单元推进到 Removing/Terminated，拆除先拿到锁时
     * 这里复查不到 Ready，就不发总线变化，避免把已 Terminated 的单元重新
     * 暴露给 PnP。
     */
    if (ready) {
        BOOLEAN stillReady;

        KeWaitForSingleObject(&Adapter->LifecycleMutex,
                              Executive,
                              KernelMode,
                              FALSE,
                              NULL);
        KeAcquireSpinLock(&unit->Lock, &oldIrql);
        stillReady = (unit->State == YdUnitReady);
        KeReleaseSpinLock(&unit->Lock, oldIrql);
        if (stillReady && (Adapter->PrepareStop == 0)) {
            YdAdapterBusChange(Adapter);
        }
        KeReleaseMutex(&Adapter->LifecycleMutex, FALSE);
    }
    KeSetEvent(&unit->PrepareDoneEvent, IO_NO_INCREMENT, FALSE);
}

/*
 * 常驻 worker：只在 HwInitialize 创建一次。ConfigureUnit 置
 * PrepareRequested 并 signal PrepareRequestEvent；这里在 PASSIVE 上执行
 * 握手。适配器停止时置 PrepareStop，worker 不再访问单元并退出。
 */
static
VOID
YdPrepareThreadRoutine(
    _In_ PVOID Context)
{
    YD_ADAPTER *adapter = (YD_ADAPTER *)Context;
    KEVENT *objects[2];

    for (;;) {
        objects[0] = &adapter->PrepareRequestEvent;
        objects[1] = &adapter->PrepareStopEvent;
        (VOID)KeWaitForMultipleObjects(2,
                                       (PVOID *)objects,
                                       WaitAny,
                                       Executive,
                                       KernelMode,
                                       FALSE,
                                       NULL,
                                       NULL);

        if (adapter->PrepareStop != 0) {
            break;
        }

        if (InterlockedExchange(&adapter->PrepareRequested, 0) == 0) {
            continue;
        }

        YdPrepareRun(adapter);
    }

    /* 置 PrepareExited 之后不再访问 adapter/单元；YdPrepareStop 等它退出。 */
    KeSetEvent(&adapter->PrepareExited, IO_NO_INCREMENT, FALSE);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

NTSTATUS
YdPrepareStart(
    _Inout_ YD_ADAPTER *Adapter)
{
    HANDLE handle = NULL;
    NTSTATUS status;

    Adapter->PrepareRequested = 0;
    Adapter->PrepareStop = 0;
    Adapter->PrepareStarted = 0;
    KeInitializeEvent(&Adapter->PrepareRequestEvent,
                      SynchronizationEvent,
                      FALSE);
    KeInitializeEvent(&Adapter->PrepareStopEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&Adapter->PrepareExited, NotificationEvent, FALSE);

    status = PsCreateSystemThread(&handle,
                                  THREAD_ALL_ACCESS,
                                  NULL,
                                  NULL,
                                  NULL,
                                  YdPrepareThreadRoutine,
                                  Adapter);
    if (NT_SUCCESS(status)) {
        InterlockedExchange(&Adapter->PrepareStarted, 1);
        ZwClose(handle);
    }

    return status;
}

NTSTATUS
YdUnitRequestPrepare(
    _Inout_ YD_ADAPTER *Adapter)
{
    if (Adapter->PrepareStarted == 0) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (Adapter->PrepareStop != 0) {
        return STATUS_CANCELLED;
    }

    /* 非阻塞：只置位并唤醒常驻 worker，控制命令栈不做线程生命周期。 */
    InterlockedExchange(&Adapter->PrepareRequested, 1);
    KeSetEvent(&Adapter->PrepareRequestEvent, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

VOID
YdPrepareStop(
    _Inout_ YD_ADAPTER *Adapter)
{
    if (Adapter->PrepareStarted == 0) {
        return;
    }

    InterlockedExchange(&Adapter->PrepareStop, 1);
    KeSetEvent(&Adapter->PrepareRequestEvent, IO_NO_INCREMENT, FALSE);
    KeSetEvent(&Adapter->PrepareStopEvent, IO_NO_INCREMENT, FALSE);
    KeWaitForSingleObject(&Adapter->PrepareExited,
                          Executive,
                          KernelMode,
                          FALSE,
                          NULL);
}

