/*++
    scsi/commands.c - CDB 分发与各标准指令。

    行为照 2026-12-07-driver-protocol-contract.md §8.2；UA latch 的消费规则见 §3.7。
    数据缓冲是 StorPort 建立的非分页系统映射（MapBuffers = ALL），任意 IRQL 可写。
--*/

#include "../core/defs.h"

#define YD_SCSI_STATUS_GOOD            0x00
#define YD_SCSI_STATUS_CHECK_CONDITION 0x02
#define YD_SCSI_STATUS_BUSY            0x08

static
ULONG
YdGetBe32(
    _In_ const UCHAR *Bytes)
{
    return ((ULONG)Bytes[0] << 24) | ((ULONG)Bytes[1] << 16) |
           ((ULONG)Bytes[2] << 8) | (ULONG)Bytes[3];
}

static
ULONG64
YdGetBe64(
    _In_ const UCHAR *Bytes)
{
    return ((ULONG64)YdGetBe32(Bytes) << 32) | (ULONG64)YdGetBe32(Bytes + 4);
}

static
VOID
YdPutBe32(
    _Out_writes_bytes_(4) PUCHAR Bytes,
    _In_ ULONG Value)
{
    Bytes[0] = (UCHAR)(Value >> 24);
    Bytes[1] = (UCHAR)(Value >> 16);
    Bytes[2] = (UCHAR)(Value >> 8);
    Bytes[3] = (UCHAR)Value;
}

static
VOID
YdPutBe64(
    _Out_writes_bytes_(8) PUCHAR Bytes,
    _In_ ULONG64 Value)
{
    YdPutBe32(Bytes, (ULONG)(Value >> 32));
    YdPutBe32(Bytes + 4, (ULONG)Value);
}

static
VOID
YdSrbOk(
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb)
{
    SrbSetSrbStatus(Srb, SRB_STATUS_SUCCESS);
    SrbSetScsiStatus(Srb, YD_SCSI_STATUS_GOOD);
}

static
VOID
YdSrbOverrun(
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb)
{
    SrbSetSrbStatus(Srb, SRB_STATUS_DATA_OVERRUN);
    SrbSetScsiStatus(Srb, YD_SCSI_STATUS_GOOD);
}

/* UA latch：命中则本条命令以 UNIT ATTENTION 失败并清 latch。 */
static
BOOLEAN
YdConsumeUa(
    _Inout_ YD_TARGET *Target,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb)
{
    if (YdStateConsumeUa(Target)) {
        YdSrbFailSense(Srb, SRB_STATUS_ERROR, 0x06, 0x28, 0x00);
        return TRUE;
    }
    return FALSE;
}

static
BOOLEAN
YdParseRw(
    _In_ const UCHAR *Cdb,
    _In_ ULONG CdbLength,
    _Out_ ULONG64 *Lba,
    _Out_ ULONG *Blocks)
{
    switch (Cdb[0]) {
    case 0x08: /* READ(6) */
    case 0x0A: /* WRITE(6) */
        if (CdbLength < 6) {
            return FALSE;
        }
        *Lba = ((ULONG64)(Cdb[1] & 0x1F) << 16) | ((ULONG64)Cdb[2] << 8) | Cdb[3];
        *Blocks = (Cdb[4] == 0) ? 256u : (ULONG)Cdb[4];
        return TRUE;

    case 0x28: /* READ(10) */
    case 0x2A: /* WRITE(10) */
        if (CdbLength < 10) {
            return FALSE;
        }
        *Lba = YdGetBe32(Cdb + 2);
        *Blocks = ((ULONG)Cdb[7] << 8) | Cdb[8];
        return TRUE;

    case 0xA8: /* READ(12) */
    case 0xAA: /* WRITE(12) */
        if (CdbLength < 12) {
            return FALSE;
        }
        *Lba = YdGetBe32(Cdb + 2);
        *Blocks = YdGetBe32(Cdb + 6);
        return TRUE;

    case 0x88: /* READ(16) */
    case 0x8A: /* WRITE(16) */
        if (CdbLength < 16) {
            return FALSE;
        }
        *Lba = YdGetBe64(Cdb + 2);
        *Blocks = YdGetBe32(Cdb + 10);
        return TRUE;

    default:
        return FALSE;
    }
}

/* ------------------------------------------------------------------ */
/* INQUIRY                                                             */
/* ------------------------------------------------------------------ */

static
VOID
YdInquiryStandard(
    _Inout_ YD_TARGET *Target,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb)
{
    PUCHAR data;

    if (Srb->DataTransferLength < 36) {
        YdSrbOverrun(Srb);
        return;
    }

    data = (PUCHAR)Srb->DataBuffer;
    RtlZeroMemory(data, 36);

    data[0] = 0x00;             /* Direct access, qualifier active */
    data[1] = 0x80;             /* RemovableMedia = TRUE */
    data[2] = 0x05;             /* Version */
    data[3] = 0x02;             /* Response data format */
    data[4] = 31;               /* Additional length */
    data[7] = 0x02;             /* CommandQueue = TRUE */

    RtlCopyMemory(data + 8, "Zightch ", 8);
    RtlCopyMemory(data + 16, "YumeDisk        ", 16);
    RtlCopyMemory(data + 32, "1.0 ", 4);

    YdStateSetSystemConfirmed(Target);
    StorPortSetDeviceQueueDepth(Target->Adapter->StorPortHandle,
                                (UCHAR)YD_ROOT_PATH_ID,
                                (UCHAR)Target->Index,
                                (UCHAR)YD_ROOT_LUN,
                                64);

    /* 首次枚举时注册 async notification（NOTIFY_DATA_CHANGED 用它上报）。 */
    {
        STOR_ADDR_BTL8 address;
        STOR_UNIT_ATTRIBUTES attributes;

        RtlZeroMemory(&address, sizeof(address));
        address.Type = STOR_ADDRESS_TYPE_BTL8;
        address.AddressLength = STOR_ADDR_BTL8_ADDRESS_LENGTH;
        address.Path = (UCHAR)YD_ROOT_PATH_ID;
        address.Target = (UCHAR)Target->Index;
        address.Lun = (UCHAR)YD_ROOT_LUN;

        RtlZeroMemory(&attributes, sizeof(attributes));
        attributes.AsyncNotificationSupported = 1;

        (VOID)StorPortSetUnitAttributes(Target->Adapter->StorPortHandle,
                                        (PSTOR_ADDRESS)&address,
                                        attributes);
    }

    YdSrbOk(Srb);
}

static
VOID
YdInquiryVpdSupported(
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb)
{
    PUCHAR data;

    if (Srb->DataTransferLength < 6) {
        YdSrbOverrun(Srb);
        return;
    }

    data = (PUCHAR)Srb->DataBuffer;
    RtlZeroMemory(data, 6);
    data[0] = 0x00;             /* Qualifier + type, same as standard INQUIRY */
    data[1] = 0x00;             /* Page code 0x00, supported pages */
    data[3] = 2;                /* Page length */
    data[4] = 0x00;
    data[5] = 0xB1;
    YdSrbOk(Srb);
}

static
VOID
YdInquiryVpdBlockCharacteristics(
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb)
{
    PUCHAR data;
    ULONG length;

    if (Srb->DataTransferLength < 8) {
        YdSrbOverrun(Srb);
        return;
    }

    length = Srb->DataTransferLength;
    if (length > 64) {
        length = 64;
    }

    data = (PUCHAR)Srb->DataBuffer;
    RtlZeroMemory(data, length);
    data[1] = 0xB1;
    data[3] = 0x3C;             /* Page length */
    if (length >= 8) {
        data[4] = 0x00;
        data[5] = 0x01;         /* MediumRotationRate = 1 (non-rotating) */
    }
    YdSrbOk(Srb);
}

/* ------------------------------------------------------------------ */
/* 容量与模式页                                                         */
/* ------------------------------------------------------------------ */

static
VOID
YdReadCapacity10(
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ const YD_GEOMETRY *Geometry)
{
    PUCHAR data;
    ULONG64 maxLba;

    if (Srb->DataTransferLength < 8) {
        YdSrbOverrun(Srb);
        return;
    }

    maxLba = (Geometry->SectorCount > 0) ? (Geometry->SectorCount - 1) : 0;
    if (maxLba > 0xFFFFFFFFULL) {
        maxLba = 0xFFFFFFFFULL;
    }

    data = (PUCHAR)Srb->DataBuffer;
    YdPutBe32(data, (ULONG)maxLba);
    YdPutBe32(data + 4, Geometry->SectorSize);
    YdSrbOk(Srb);
}

static
VOID
YdReadCapacity16(
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ const YD_GEOMETRY *Geometry)
{
    PUCHAR data;
    ULONG length;
    ULONG64 maxLba;
    ULONG total;

    if (Srb->DataTransferLength < 32) {
        YdSrbOverrun(Srb);
        return;
    }

    total = (Srb->DataTransferLength >= 64) ? 64 : 32;
    length = Srb->DataTransferLength;
    if (length > total) {
        length = total;
    }

    maxLba = (Geometry->SectorCount > 0) ? (Geometry->SectorCount - 1) : 0;

    data = (PUCHAR)Srb->DataBuffer;
    RtlZeroMemory(data, length);
    YdPutBe64(data, maxLba);
    YdPutBe32(data + 8, Geometry->SectorSize);
    YdSrbOk(Srb);
}

static
VOID
YdModeSense(
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ const UCHAR *Cdb,
    _In_ BOOLEAN TenByte,
    _In_ const YD_GEOMETRY *Geometry)
{
    UCHAR pageCode = (UCHAR)(Cdb[2] & 0x3F);
    ULONG needed = TenByte ? 20 : 16;
    PUCHAR data;
    PUCHAR page;

    if ((pageCode != 0x08) && (pageCode != 0x3F)) {
        YdSrbFailSense(Srb, SRB_STATUS_INVALID_REQUEST, 0x05, 0x24, 0x00);
        return;
    }

    if (Srb->DataTransferLength < needed) {
        YdSrbOverrun(Srb);
        return;
    }

    data = (PUCHAR)Srb->DataBuffer;
    RtlZeroMemory(data, needed);

    if (TenByte) {
        data[0] = 0x00;
        data[1] = (UCHAR)(needed - 2);
        data[3] = Geometry->ReadOnly ? 0x80 : 0x00;
        page = data + 8;
    } else {
        data[0] = (UCHAR)(needed - 1);
        data[2] = Geometry->ReadOnly ? 0x80 : 0x00;
        page = data + 4;
    }

    page[0] = 0x08;             /* Caching page */
    page[1] = 0x0A;             /* Page length */
    /* WCE = 0：设备声明没有写缓存；FUA 不置。 */

    YdSrbOk(Srb);
}

static
VOID
YdModeSelect(
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ BOOLEAN TenByte)
{
    PUCHAR data = (PUCHAR)Srb->DataBuffer;
    ULONG length = Srb->DataTransferLength;
    ULONG offset;
    ULONG index;

    if ((data == NULL) || (length == 0)) {
        YdSrbOk(Srb);
        return;
    }

    offset = TenByte ? 8 : 4;
    if (offset >= length) {
        YdSrbOk(Srb);
        return;
    }

    /* 参数表里出现 caching page 且 WCE=1：拒绝，保持 WCE=0。 */
    index = offset;
    while ((index + 2) <= length) {
        UCHAR code = (UCHAR)(data[index] & 0x3F);
        UCHAR pageLength = data[index + 1];

        if (index + 2 + pageLength > length) {
            break;
        }

        if (code == 0x08) {
            if ((pageLength >= 2) && ((data[index + 2] & 0x04) != 0)) {
                YdSrbFailSense(Srb, SRB_STATUS_ERROR, 0x05, 0x26, 0x00);
                return;
            }
            break;
        }

        index += 2 + pageLength;
    }

    YdSrbOk(Srb);
}

/* ------------------------------------------------------------------ */
/* 读 / 写                                                             */
/* ------------------------------------------------------------------ */

static
BOOLEAN
YdReadCdb(
    _Inout_ YD_TARGET *Target,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ const UCHAR *Cdb,
    _In_ ULONG CdbLength)
{
    ULONG64 lba = 0;
    ULONG blocks = 0;
    YD_GEOMETRY geometry;

    if (!YdParseRw(Cdb, CdbLength, &lba, &blocks)) {
        YdSrbFailSense(Srb, SRB_STATUS_INVALID_REQUEST, 0x05, 0x24, 0x00);
        return TRUE;
    }

    YdStateGetGeometry(Target, &geometry);

    if ((ULONG64)blocks * geometry.SectorSize != Srb->DataTransferLength) {
        YdSrbFailSense(Srb, SRB_STATUS_INVALID_REQUEST, 0x05, 0x24, 0x00);
        return TRUE;
    }

    if (Srb->DataTransferLength == 0) {
        YdSrbOk(Srb);
        return TRUE;
    }

    if (YdConsumeUa(Target, Srb)) {
        return TRUE;
    }

    /* 先把目标范围收在盘内再用 lba 算 offset：lba * SectorSize 不能回绕，
       媒体 / 队列也就不会被一个回绕后的小 offset 骗过。减法先判 lba，
       避免 SectorCount - lba 下溢。 */
    if ((lba > geometry.SectorCount) ||
        ((ULONG64)blocks > geometry.SectorCount - lba)) {
        YdSrbFailSense(Srb, SRB_STATUS_ERROR, 0x05, 0x21, 0x00);
        return TRUE;
    }

    {
        ULONG64 offset = lba * geometry.SectorSize;

        if (YdMediaTryServe(Target, Srb, offset, Srb->DataTransferLength, FALSE)) {
            return FALSE;       /* 媒体 worker 完成 */
        }
    }

    /* 被拒绝时队列已经写好最终状态，这里只上报完成；接管时由队列完成。 */
    if (!YdReadQueue(Target, Srb, lba)) {
        YdSrbNotifyComplete(Target->Adapter, Srb);
    }
    return FALSE;
}

static
BOOLEAN
YdWriteCdb(
    _Inout_ YD_TARGET *Target,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ const UCHAR *Cdb,
    _In_ ULONG CdbLength)
{
    ULONG64 lba = 0;
    ULONG blocks = 0;
    YD_GEOMETRY geometry;

    if (!YdParseRw(Cdb, CdbLength, &lba, &blocks)) {
        YdSrbFailSense(Srb, SRB_STATUS_INVALID_REQUEST, 0x05, 0x24, 0x00);
        return TRUE;
    }

    YdStateGetGeometry(Target, &geometry);

    if ((ULONG64)blocks * geometry.SectorSize != Srb->DataTransferLength) {
        YdSrbFailSense(Srb, SRB_STATUS_INVALID_REQUEST, 0x05, 0x24, 0x00);
        return TRUE;
    }

    if (Srb->DataTransferLength == 0) {
        YdSrbOk(Srb);
        return TRUE;
    }

    if (YdStateEjectPending(Target)) {
        /* 弹出等待期间的新写：ABORTED COMMAND，避免 classpnp 摘设备或重试。 */
        YdSrbFailSense(Srb, SRB_STATUS_ERROR, 0x0B, 0x00, 0x00);
        return TRUE;
    }

    if (geometry.ReadOnly) {
        YdSrbFailSense(Srb, SRB_STATUS_ERROR, 0x07, 0x27, 0x00);
        return TRUE;
    }

    if (YdConsumeUa(Target, Srb)) {
        return TRUE;
    }

    /* 同读路径：先做无溢出的范围校验，避免 lba * SectorSize 回绕后
       静默改写盘首。 */
    if ((lba > geometry.SectorCount) ||
        ((ULONG64)blocks > geometry.SectorCount - lba)) {
        YdSrbFailSense(Srb, SRB_STATUS_ERROR, 0x05, 0x21, 0x00);
        return TRUE;
    }

    {
        ULONG64 offset = lba * geometry.SectorSize;

        if (YdMediaTryServe(Target, Srb, offset, Srb->DataTransferLength, TRUE)) {
            return FALSE;       /* 媒体 worker 完成 */
        }
    }

    if (!YdWriteQueue(Target, Srb, lba)) {
        YdSrbNotifyComplete(Target->Adapter, Srb);
    }
    return FALSE;
}

/* ------------------------------------------------------------------ */
/* 分发                                                                */
/* ------------------------------------------------------------------ */

/* 生命周期队列非空：让系统稍后重试这笔弹出。 */
static
BOOLEAN
YdSrbBusy(
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb)
{
    SrbSetSrbStatus(Srb, SRB_STATUS_BUSY);
    SrbSetScsiStatus(Srb, YD_SCSI_STATUS_BUSY);
    return TRUE;
}

/* START STOP UNIT(LoEj=1)：系统安全弹出。受理是 CDB 层的职责，执行是控制器
   队列里的两段作业；这里只决定入队、成功（盘已经被系统移除）还是 BUSY。 */
static
BOOLEAN
YdHandleEject(
    _Inout_ YD_TARGET *Target,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ BOOLEAN NoFlush)
{
    YD_ADAPTER *adapter = Target->Adapter;
    ULONG targetId = Target->Index;
    YD_LIFECYCLE lifecycle;
    YD_JOB *job;
    NTSTATUS status;

    /* 队列非空（有当前作业或排队的作业）：系统稍后重试。 */
    if (YdControllerQueueBusy(adapter)) {
        return YdSrbBusy(Srb);
    }

    lifecycle = YdStateGetLifecycle(Target);

    if (lifecycle == YdLifecycleEmpty) {
        if (YdEventTargetRemovedPending(adapter, targetId)) {
            /* 盘已经被系统移除、应用还没取走 TargetRemoved：弹出视为已完成，
               不产生 StopPending。 */
            YdSrbOk(Srb);
            return TRUE;
        }

        YdSrbComplete(adapter, Srb, STATUS_DEVICE_NOT_CONNECTED);
        return FALSE;
    }

    if (lifecycle != YdLifecycleReady) {
        /* Removing：拆除作业必然占着队列，防御性按 BUSY 处理。 */
        return YdSrbBusy(Srb);
    }

    job = YdJobAllocate(adapter);
    if (job == NULL) {
        YdSrbComplete(adapter, Srb, STATUS_INSUFFICIENT_RESOURCES);
        return FALSE;
    }

    RtlZeroMemory(job, sizeof(*job));
    job->Kind = YdJobEject;
    job->TargetId = targetId;
    job->NoFlush = NoFlush;
    job->Result = STATUS_SUCCESS;
    job->Srb = Srb;

    status = YdControllerSubmitIfIdle(adapter, job);
    if (status != STATUS_SUCCESS) {
        YdJobFree(adapter, job);
        if (status == STATUS_DEVICE_BUSY) {
            return YdSrbBusy(Srb);
        }
        YdSrbComplete(adapter, Srb, status);
        return FALSE;
    }

    /* 所有权交给控制器：完成由弹出作业收口。 */
    return FALSE;
}

static
BOOLEAN
YdHandleStartStopUnit(
    _Inout_ YD_TARGET *Target,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ const UCHAR *Cdb)
{
    UCHAR byte1 = Cdb[1];
    UCHAR byte4 = Cdb[4];
    BOOLEAN loej = ((byte4 & 0x02) != 0);
    BOOLEAN start = ((byte4 & 0x01) != 0);
    BOOLEAN noFlush = ((byte4 & 0x04) != 0) || ((byte1 & 0x01) != 0);
    YD_ADAPTER *adapter = Target->Adapter;
    YD_FLUSH_JOB *job;

    if (loej) {
        return YdHandleEject(Target, Srb, noFlush);
    }

    /* 停转（LoEj=0）仍要求盘存在。 */
    if (!YdStateIsPresent(Target)) {
        YdSrbComplete(adapter, Srb, STATUS_DEVICE_NOT_CONNECTED);
        return FALSE;
    }

    /* 启动或 IMMED/NO_FLUSH：没有要等的排空，直接成功。 */
    if (start || noFlush) {
        YdSrbOk(Srb);
        return TRUE;
    }

    job = YdFlushJobAllocate(adapter);
    if (job == NULL) {
        YdSrbComplete(adapter, Srb, STATUS_INSUFFICIENT_RESOURCES);
        return FALSE;
    }

    RtlZeroMemory(job, sizeof(*job));

    /* START STOP UNIT(Start=0, LoEj=0) 是停转：SBC 要求先排空 cache，
       复用 flush 作业。 */
    job->Kind = YdFlushKindFlush;
    job->TargetId = Target->Index;
    job->Srb = Srb;
    job->Targets[Target->Index / 32] |= (1UL << (Target->Index % 32));

    (VOID)YdFlushSubmit(adapter, job);
    return FALSE;
}

static
BOOLEAN
YdHandleSynchronizeCache(
    _Inout_ YD_TARGET *Target,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb)
{
    YD_FLUSH_JOB *job = YdFlushJobAllocate(Target->Adapter);

    if (job == NULL) {
        YdSrbComplete(Target->Adapter, Srb, STATUS_INSUFFICIENT_RESOURCES);
        return FALSE;
    }

    RtlZeroMemory(job, sizeof(*job));
    job->Kind = YdFlushKindFlush;
    job->Srb = Srb;
    job->Targets[Target->Index / 32] |= (1UL << (Target->Index % 32));

    (VOID)YdFlushSubmit(Target->Adapter, job);
    return FALSE;
}

/* 返回值约定（只有 YdHandleExecuteScsi 一个调用点）：
     TRUE  = 状态已经写好，但 SRB 还没完成，由调用方发 RequestComplete；
     FALSE = 所有权已经交出（读/写队列、媒体 worker、flush 作业），
             或者本函数内部已经完成过，调用方不得再碰。 */
BOOLEAN
YdHandleCdb(
    _Inout_ YD_TARGET *Target,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ const UCHAR *Cdb,
    _In_ ULONG CdbLength)
{
    YD_ADAPTER *adapter = Target->Adapter;
    YD_GEOMETRY geometry;
    UCHAR opcode = Cdb[0];

    YD_TRACE_ARG2("CDB:in", opcode, Target->Index);

    YdStateGetGeometry(Target, &geometry);

    /* REPORT LUNS 在 target 未就绪时也要能回答；START STOP UNIT 的弹出受理
       （LoEj=1）自己判定“盘已移除”与 BUSY，不能在这里按 Present 直接失败。 */
    if ((opcode != 0xA0) && (opcode != 0x1B) && !geometry.Present) {
        YdSrbComplete(adapter, Srb, STATUS_DEVICE_NOT_CONNECTED);
        return FALSE;
    }

    switch (opcode) {
    case 0x00: /* TEST UNIT READY */
        if (YdConsumeUa(Target, Srb)) {
            return TRUE;
        }
        YdSrbOk(Srb);
        return TRUE;

    case 0x03: /* REQUEST SENSE */
    {
        PUCHAR data = (PUCHAR)Srb->DataBuffer;
        ULONG used = Srb->DataTransferLength;

        if ((data == NULL) || (used == 0)) {
            YdSrbOk(Srb);
            return TRUE;
        }
        if (used > 18) {
            used = 18;
        }

        RtlZeroMemory(data, used);
        data[0] = 0x70;         /* used == 0 已经早退，这里至少 1 字节 */
        if (used >= 8) {
            data[7] = (UCHAR)(used - 8);
        }
        if (YdStateConsumeUa(Target)) {
            if (used >= 3) {
                data[2] = 0x06;     /* UNIT ATTENTION */
            }
            if (used >= 14) {
                data[12] = 0x28;
                data[13] = 0x00;
            }
        }
        YdSrbOk(Srb);
        return TRUE;
    }

    case 0x12: /* INQUIRY */
        if (CdbLength < 6) {
            YdSrbFailSense(Srb, SRB_STATUS_INVALID_REQUEST, 0x05, 0x24, 0x00);
            return TRUE;
        }
        if ((Cdb[1] & 0x01) != 0) {
            switch (Cdb[2]) {
            case 0x00:
                YdInquiryVpdSupported(Srb);
                break;
            case 0xB1:
                YdInquiryVpdBlockCharacteristics(Srb);
                break;
            default:
                YdSrbFailSense(Srb, SRB_STATUS_INVALID_REQUEST, 0x05, 0x24, 0x00);
                break;
            }
        } else {
            YdInquiryStandard(Target, Srb);
        }
        return TRUE;

    case 0x1A: /* MODE SENSE(6) */
    case 0x5A: /* MODE SENSE(10) */
        if (CdbLength < 6) {
            YdSrbFailSense(Srb, SRB_STATUS_INVALID_REQUEST, 0x05, 0x24, 0x00);
            return TRUE;
        }
        if (YdConsumeUa(Target, Srb)) {
            return TRUE;
        }
        YdModeSense(Srb, Cdb, (BOOLEAN)(opcode == 0x5A), &geometry);
        return TRUE;

    case 0x15: /* MODE SELECT(6) */
    case 0x55: /* MODE SELECT(10) */
        if (CdbLength < 6) {
            YdSrbFailSense(Srb, SRB_STATUS_INVALID_REQUEST, 0x05, 0x24, 0x00);
            return TRUE;
        }
        YdModeSelect(Srb, (BOOLEAN)(opcode == 0x55));
        return TRUE;

    case 0x1B: /* START STOP UNIT */
        if (CdbLength < 6) {
            YdSrbFailSense(Srb, SRB_STATUS_INVALID_REQUEST, 0x05, 0x24, 0x00);
            return TRUE;
        }
        return YdHandleStartStopUnit(Target, Srb, Cdb);

    case 0x1E: /* ALLOW MEDIUM REMOVAL */
        YdSrbOk(Srb);
        return TRUE;

    case 0x25: /* READ CAPACITY(10) */
        if (YdConsumeUa(Target, Srb)) {
            return TRUE;
        }
        YdReadCapacity10(Srb, &geometry);
        return TRUE;

    case 0x9E: /* READ CAPACITY(16) */
        if (CdbLength < 16 || (Cdb[1] & 0x1F) != 0x10) {
            YdSrbFailSense(Srb, SRB_STATUS_INVALID_REQUEST, 0x05, 0x24, 0x00);
            return TRUE;
        }
        if (YdConsumeUa(Target, Srb)) {
            return TRUE;
        }
        YdReadCapacity16(Srb, &geometry);
        return TRUE;

    case 0x2F: /* VERIFY(10) */
    case 0x8F: /* VERIFY(16) */
        if (YdConsumeUa(Target, Srb)) {
            return TRUE;
        }
        YdSrbOk(Srb);
        return TRUE;

    case 0x35: /* SYNCHRONIZE CACHE(10) */
        return YdHandleSynchronizeCache(Target, Srb);

    case 0x08:
    case 0x28:
    case 0xA8:
    case 0x88:
        return YdReadCdb(Target, Srb, Cdb, CdbLength);

    case 0x0A:
    case 0x2A:
    case 0xAA:
    case 0x8A:
        return YdWriteCdb(Target, Srb, Cdb, CdbLength);

    case 0xA0: /* REPORT LUNS */
    {
        PUCHAR data = (PUCHAR)Srb->DataBuffer;

        if ((data == NULL) || (Srb->DataTransferLength < 16)) {
            YdSrbOverrun(Srb);
            return TRUE;
        }
        RtlZeroMemory(data, 16);
        YdPutBe32(data, 8);     /* LunListLength */
        /* data[8..15] 是 LUN 0 */
        YdSrbOk(Srb);
        return TRUE;
    }

    default:
        YdSrbFailSense(Srb, SRB_STATUS_INVALID_REQUEST, 0x05, 0x24, 0x00);
        return TRUE;
    }
}
