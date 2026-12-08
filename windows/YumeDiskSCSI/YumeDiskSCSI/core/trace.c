/*++
    core/trace.c - 临时诊断点（定位 PnP 卡死用，排查结束整份删除）。

    记录点在任意 IRQL 都可用：只往一个非分页环里写，不拿锁、不分配、不等待，
    所以 HwStorStartIo（DISPATCH）上的 PnP SRB 也留得下。
    另起一个 PASSIVE 线程把环里的新条目追加到 C:\yumetrace.log。

    落点选文件而不是注册表：PnP 安装/摘除期间 CM 锁在别人手里，注册表写会一直
    阻塞，正好在最需要日志的时候失明；文件栈与虚拟磁盘无关，不受这个影响。

    线程在 HwFreeAdapterResources 里 YdTraceStop() 停掉并 join，
    免得驱动卸载时被自己创建的线程拖住。
--*/

#include "defs.h"

#if YD_TRACE

#define YD_TRACE_FILE       L"\\??\\C:\\yumetrace.log"
#define YD_TRACE_RING_MAX   1024
#define YD_TRACE_RING_MASK  (YD_TRACE_RING_MAX - 1)
#define YD_TRACE_BATCH      1024

typedef struct _YD_TRACE_ENTRY {
    volatile LONG Ready;        /* 发布标记：等于 (位置 + 1) 表示这条可读 */
    const char *Site;
    ULONG_PTR Arg0;
    ULONG_PTR Arg1;
    ULONG64 Tick;
    UCHAR Irql;
} YD_TRACE_ENTRY;

static YD_TRACE_ENTRY *YdTraceRing;
static volatile LONG64 YdTraceHead;     /* 生产者占用到的位置 */
static LONG64 YdTraceTail;              /* 消费者已经写出去的位置 */
static KEVENT YdTraceWake;
static volatile LONG YdTraceStopping;
static PETHREAD YdTraceThread;
static HANDLE YdTraceFile;
static char YdTraceBuffer[YD_TRACE_BATCH];

/* ------------------------------------------------------------------ */
/* 生产者：任意 IRQL                                                    */
/* ------------------------------------------------------------------ */

VOID
YdTracePoint(
    _In_z_ const char *Site,
    _In_ ULONG_PTR Arg0,
    _In_ ULONG_PTR Arg1)
{
    LONG64 pos;
    YD_TRACE_ENTRY *entry;

    DbgPrint("YDS [%s] %x %x\n", Site, (ULONG)Arg0, (ULONG)Arg1);

    if (YdTraceRing == NULL) {
        return;
    }

    pos = InterlockedIncrement64((volatile LONG64 *)&YdTraceHead) - 1;
    entry = &YdTraceRing[pos & YD_TRACE_RING_MASK];

    entry->Site = Site;
    entry->Arg0 = Arg0;
    entry->Arg1 = Arg1;
    entry->Tick = KeQueryInterruptTime();
    entry->Irql = (UCHAR)KeGetCurrentIrql();
    KeMemoryBarrier();
    InterlockedExchange((volatile LONG *)&entry->Ready, (LONG)((ULONG)pos + 1));

    KeSetEvent(&YdTraceWake, IO_NO_INCREMENT, FALSE);
}

/* ------------------------------------------------------------------ */
/* 消费者：PASSIVE                                                      */
/* ------------------------------------------------------------------ */

static const char YdTraceHexDigits[] = "0123456789abcdef";

static
VOID
YdTraceAppendNumber(
    _Inout_ ULONG *Cursor,
    _In_ ULONG_PTR Value,
    _In_ ULONG Digits,
    _In_ BOOLEAN Decimal)
{
    ULONG index;

    for (index = 0; index < Digits; index++) {
        if (Decimal) {
            ULONG divisor = 1;
            ULONG step;

            for (step = 1; step < (Digits - index); step++) {
                divisor *= 10;
            }
            YdTraceBuffer[*Cursor] = (char)('0' + ((Value / divisor) % 10));
        } else {
            YdTraceBuffer[*Cursor] =
                YdTraceHexDigits[(Value >> ((Digits - 1 - index) * 4)) & 0xF];
        }
        (*Cursor)++;
    }
}

static
ULONG
YdTraceFormat(
    _In_ ULONG Cursor,
    _In_ ULONG64 Seq,
    _In_ const YD_TRACE_ENTRY *Entry)
{
    ULONG cursor = Cursor;
    ULONG index;

    YdTraceAppendNumber(&cursor, (ULONG_PTR)Seq, 8, TRUE);
    YdTraceBuffer[cursor++] = ' ';

    for (index = 0;
         (Entry->Site[index] != '\0') && (cursor < (YD_TRACE_BATCH - 96));
         index++) {
        YdTraceBuffer[cursor++] = Entry->Site[index];
    }

    YdTraceBuffer[cursor++] = ' ';
    YdTraceBuffer[cursor++] = 'i';
    YdTraceBuffer[cursor++] = 'r';
    YdTraceBuffer[cursor++] = 'q';
    YdTraceBuffer[cursor++] = 'l';
    YdTraceBuffer[cursor++] = '=';
    YdTraceBuffer[cursor++] = (char)('0' + (Entry->Irql % 10));

    YdTraceBuffer[cursor++] = ' ';
    YdTraceBuffer[cursor++] = 'a';
    YdTraceBuffer[cursor++] = '=';
    YdTraceAppendNumber(&cursor, Entry->Arg0, 8, FALSE);

    YdTraceBuffer[cursor++] = ' ';
    YdTraceBuffer[cursor++] = 'b';
    YdTraceBuffer[cursor++] = '=';
    YdTraceAppendNumber(&cursor, Entry->Arg1, 8, FALSE);

    YdTraceBuffer[cursor++] = ' ';
    YdTraceBuffer[cursor++] = 't';
    YdTraceBuffer[cursor++] = '=';
    YdTraceAppendNumber(&cursor, (ULONG_PTR)(Entry->Tick >> 32), 8, FALSE);
    YdTraceAppendNumber(&cursor, (ULONG_PTR)Entry->Tick, 8, FALSE);

    YdTraceBuffer[cursor++] = '\r';
    YdTraceBuffer[cursor++] = '\n';

    return cursor;
}

static
VOID
YdTraceDrain(
    _In_ HANDLE File)
{
    for (;;) {
        LONG64 head = YdTraceHead;
        ULONG used = 0;

        if (YdTraceTail >= head) {
            break;
        }

        /* 环被生产者套圈了：丢掉追不上的旧条目。 */
        if ((head - YdTraceTail) > YD_TRACE_RING_MAX) {
            YdTraceTail = head - YD_TRACE_RING_MAX;
            continue;
        }

        while ((YdTraceTail < head) && (used < (YD_TRACE_BATCH - 128))) {
            YD_TRACE_ENTRY *entry = &YdTraceRing[YdTraceTail & YD_TRACE_RING_MASK];

            if (entry->Ready != (LONG)((ULONG)YdTraceTail + 1)) {
                break;      /* 生产者还没发布完这一条，下一轮再来 */
            }

            used = YdTraceFormat(used, (ULONG64)YdTraceTail + 1, entry);
            YdTraceTail++;
        }

        if ((used != 0) && (File != NULL)) {
            IO_STATUS_BLOCK statusBlock;

            (VOID)ZwWriteFile(File,
                              NULL,
                              NULL,
                              NULL,
                              &statusBlock,
                              YdTraceBuffer,
                              used,
                              NULL,
                              NULL);
        }
    }
}

static
VOID
YdTraceOpenFile(
    _Out_ PHANDLE File)
{
    UNICODE_STRING path;
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK statusBlock;

    *File = NULL;
    RtlInitUnicodeString(&path, YD_TRACE_FILE);
    InitializeObjectAttributes(&attributes,
                               &path,
                               OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE,
                               NULL,
                               NULL);

    (VOID)ZwCreateFile(File,
                       FILE_APPEND_DATA | SYNCHRONIZE,
                       &attributes,
                       &statusBlock,
                       NULL,
                       FILE_ATTRIBUTE_NORMAL,
                       FILE_SHARE_READ | FILE_SHARE_WRITE,
                       FILE_OPEN_IF,
                       FILE_SYNCHRONOUS_IO_NONALERT | FILE_WRITE_THROUGH,
                       NULL,
                       0);
}

static
VOID
YdTraceThreadRoutine(
    _In_ PVOID Context)
{
    UNREFERENCED_PARAMETER(Context);

    for (;;) {
        LARGE_INTEGER timeout;

        timeout.QuadPart = -10000000LL;     /* 1 秒 */
        (VOID)KeWaitForSingleObject(&YdTraceWake,
                                    Executive,
                                    KernelMode,
                                    FALSE,
                                    &timeout);

        if (YdTraceFile == NULL) {
            YdTraceOpenFile(&YdTraceFile);
        }
        YdTraceDrain(YdTraceFile);

        if (InterlockedCompareExchange(&YdTraceStopping, 0, 0) != 0) {
            break;
        }
    }

    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* ------------------------------------------------------------------ */
/* 生命周期                                                             */
/* ------------------------------------------------------------------ */

VOID
YdTraceInit(
    VOID)
{
    HANDLE handle = NULL;
    NTSTATUS status;
    PVOID thread = NULL;

    YdTraceRing = (YD_TRACE_ENTRY *)YdAlloc(sizeof(YD_TRACE_ENTRY) * YD_TRACE_RING_MAX,
                                            'TdsY');
    if (YdTraceRing == NULL) {
        return;
    }
    RtlZeroMemory(YdTraceRing, sizeof(YD_TRACE_ENTRY) * YD_TRACE_RING_MAX);

    YdTraceHead = 0;
    YdTraceTail = 0;
    YdTraceStopping = 0;
    YdTraceFile = NULL;
    KeInitializeEvent(&YdTraceWake, SynchronizationEvent, FALSE);

    status = PsCreateSystemThread(&handle,
                                  THREAD_ALL_ACCESS,
                                  NULL,
                                  NULL,
                                  NULL,
                                  YdTraceThreadRoutine,
                                  NULL);
    if (!NT_SUCCESS(status)) {
        return;
    }

    status = ObReferenceObjectByHandle(handle,
                                       THREAD_ALL_ACCESS,
                                       *PsThreadType,
                                       KernelMode,
                                       &thread,
                                       NULL);
    ZwClose(handle);
    if (!NT_SUCCESS(status)) {
        return;
    }

    YdTraceThread = (PETHREAD)thread;
    YdTracePoint("LOAD", KeGetCurrentIrql(), 0);
}

/* 只由 HwFreeAdapterResources 调用：停线程并 join，之后不再有记录点。 */
VOID
YdTraceStop(
    VOID)
{
    if (YdTraceThread == NULL) {
        return;
    }

    InterlockedExchange(&YdTraceStopping, 1);
    KeSetEvent(&YdTraceWake, IO_NO_INCREMENT, FALSE);
    KeWaitForSingleObject(YdTraceThread, Executive, KernelMode, FALSE, NULL);
    ObDereferenceObject(YdTraceThread);
    YdTraceThread = NULL;

    /* 停之前把最后一段倒出去。 */
    if (YdTraceFile == NULL) {
        YdTraceOpenFile(&YdTraceFile);
    }
    YdTraceDrain(YdTraceFile);
    if (YdTraceFile != NULL) {
        ZwClose(YdTraceFile);
        YdTraceFile = NULL;
    }
}

#endif /* YD_TRACE */
