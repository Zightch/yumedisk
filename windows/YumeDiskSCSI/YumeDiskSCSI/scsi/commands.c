/*++
    scsi/commands.c - 单单元 CDB 分发与 StorPort SRB 入口。

    路径分支只在 StartIo 里做一次：Page 准入后交给单元 page worker，Slot 走批队列；
    页路径失败不回退槽路径。
--*/

#include "../adapter/adapter.h"
#include "../core/protocol.h"
#include "../media/media.h"
#include "../queue/lifecycle/flush.h"
#include "../queue/read/read.h"
#include "../queue/write/write.h"
#include "../unit/unit.h"
#include "commands.h"
#include "sense.h"

typedef enum _YD_CDB_INTENT {
    YdCdbIntentNoOp = 0,
    YdCdbIntentEject,
    YdCdbIntentFlush,
    YdCdbIntentStart
} YD_CDB_INTENT;

typedef struct _YD_CDB_REQUEST {
    YD_CDB_INTENT Intent;
    BOOLEAN NoFlush;
} YD_CDB_REQUEST;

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
    Srb->DataTransferLength = 0;
    SrbSetSrbStatus(Srb, SRB_STATUS_DATA_OVERRUN);
    SrbSetScsiStatus(Srb, YD_SCSI_STATUS_GOOD);
}

/* The CDB allocation and the SRB mapping are independent limits. Build
   complete headers first so a short probe still reports the full size. */
static VOID
YdDataIn(_Inout_ PSTORAGE_REQUEST_BLOCK Srb, _In_ ULONG Allocation,
         _In_reads_bytes_(Size) const UCHAR *Data, _In_ ULONG Size)
{
    ULONG used = min(Size, min(Allocation, Srb->DataTransferLength));
    if (used) {
        RtlCopyMemory(Srb->DataBuffer, Data, used);
    }
    if (used < Srb->DataTransferLength) {
        Srb->DataTransferLength = used;
        SrbSetSrbStatus(Srb, SRB_STATUS_DATA_OVERRUN);
        SrbSetScsiStatus(Srb, YD_SCSI_STATUS_GOOD);
    } else {
        YdSrbOk(Srb);
    }
}

static
VOID
YdSrbBusy(
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb)
{
    SrbSetSrbStatus(Srb, SRB_STATUS_BUSY);
    SrbSetScsiStatus(Srb, YD_SCSI_STATUS_BUSY);
}

/* UA latch：命中则本条命令以 UNIT ATTENTION 失败并清 latch。 */
static
BOOLEAN
YdConsumeUa(
    _Inout_ YD_UNIT *Unit,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb)
{
    if (YdUnitConsumeUa(Unit)) {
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
    _Inout_ YD_UNIT *Unit,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ ULONG Allocation)
{
    UCHAR data[36] = {0};
    data[0] = 0x00;             /* Direct access, qualifier active */
    data[1] = 0x80;             /* RemovableMedia = TRUE */
    data[2] = 0x05;             /* Version */
    data[3] = 0x02;             /* Response data format */
    data[4] = 31;               /* Additional length */
    data[7] = 0x02;             /* CommandQueue = TRUE */

    RtlCopyMemory(data + 8, "Zightch ", 8);
    RtlCopyMemory(data + 16, "YumeDisk        ", 16);
    RtlCopyMemory(data + 32, "1.0 ", 4);

    StorPortSetDeviceQueueDepth(Unit->Adapter->StorPortHandle,
                                (UCHAR)YD_ROOT_PATH_ID,
                                (UCHAR)YD_TARGET_ID,
                                (UCHAR)YD_ROOT_LUN,
                                64);

    {
        STOR_ADDR_BTL8 address;
        STOR_UNIT_ATTRIBUTES attributes;

        RtlZeroMemory(&address, sizeof(address));
        address.Type = STOR_ADDRESS_TYPE_BTL8;
        address.AddressLength = STOR_ADDR_BTL8_ADDRESS_LENGTH;
        address.Path = (UCHAR)YD_ROOT_PATH_ID;
        address.Target = (UCHAR)YD_TARGET_ID;
        address.Lun = (UCHAR)YD_ROOT_LUN;

        RtlZeroMemory(&attributes, sizeof(attributes));
        attributes.AsyncNotificationSupported = 1;

        (VOID)StorPortSetUnitAttributes(Unit->Adapter->StorPortHandle,
                                        (PSTOR_ADDRESS)&address,
                                        attributes);
    }

    YdDataIn(Srb, Allocation, data, sizeof(data));
}

static
VOID
YdInquiryVpdSupported(
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ ULONG Allocation)
{
    UCHAR data[6] = {0};
    data[0] = 0x00;
    data[1] = 0x00;             /* Page code 0x00, supported pages */
    data[3] = 2;
    data[4] = 0x00;
    data[5] = 0xB1;
    YdDataIn(Srb, Allocation, data, sizeof(data));
}

static
VOID
YdInquiryVpdBlockCharacteristics(
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ ULONG Allocation)
{
    UCHAR data[64] = {0};
    data[1] = 0xB1;
    data[3] = 0x3C;             /* Page length */
    data[5] = 0x01;         /* Non-rotating */
    YdDataIn(Srb, Allocation, data, sizeof(data));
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
    UCHAR data[8];
    ULONG64 maxLba;

    if (Srb->DataTransferLength < 8) {
        YdSrbOverrun(Srb);
        return;
    }

    maxLba = (Geometry->SectorCount > 0) ? (Geometry->SectorCount - 1) : 0;
    if (maxLba > 0xFFFFFFFFULL) {
        maxLba = 0xFFFFFFFFULL;
    }

    YdPutBe32(data, (ULONG)maxLba);
    YdPutBe32(data + 4, Geometry->SectorSize);
    YdDataIn(Srb, sizeof(data), data, sizeof(data));
}

static
VOID
YdReadCapacity16(
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ const YD_GEOMETRY *Geometry,
    _In_ ULONG Allocation)
{
    UCHAR data[32] = {0};
    YdPutBe64(data, Geometry->SectorCount ? Geometry->SectorCount - 1 : 0);
    YdPutBe32(data + 8, Geometry->SectorSize);
    YdDataIn(Srb, Allocation, data, sizeof(data));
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
    UCHAR data[20] = {0};
    ULONG needed = TenByte ? 20 : 16;
    ULONG allocation = TenByte ? (((ULONG)Cdb[7] << 8) | Cdb[8]) : Cdb[4];
    PUCHAR page;

    if ((pageCode != 0x08) && (pageCode != 0x3F)) {
        YdSrbFailSense(Srb, SRB_STATUS_INVALID_REQUEST, 0x05, 0x24, 0x00);
        return;
    }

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

    YdDataIn(Srb, allocation, data, needed);
}

static
VOID
YdModeSelect(
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ const UCHAR *Cdb,
    _In_ BOOLEAN TenByte)
{
    PUCHAR data = (PUCHAR)Srb->DataBuffer;
    ULONG length = TenByte ? (((ULONG)Cdb[7] << 8) | Cdb[8]) : Cdb[4];
    ULONG offset = TenByte ? 8u : 4u;
    ULONG descriptors;
    ULONG index;

    if (length != Srb->DataTransferLength) goto malformed;
    if (length == 0) {
        YdSrbOk(Srb);
        return;
    }

    if (!data || length < offset) goto malformed;
    descriptors = TenByte ? (((ULONG)data[6] << 8) | data[7]) : data[3];
    if (descriptors > length - offset) goto malformed;
    index = offset + descriptors;
    while (index < length) {
        UCHAR code;
        ULONG pageLength;
        if (length - index < 2) goto malformed;
        if (data[index] & 0x40) goto malformed; /* No subpages supported. */
        code = (UCHAR)(data[index] & 0x3F);
        pageLength = data[index + 1];
        if (pageLength > length - index - 2) goto malformed;

        if (code == 0x08) {
            if (!pageLength) goto malformed;
            /* WCE 请求按成功空操作处理，不真正改变缓存状态：
               MODE SENSE 始终报告 WCE=0。设备管理器切换移除策略
               会下发 WCE=1 的 MODE SELECT，拒绝会让页面要求重启。 */
        }

        index += 2 + pageLength;
    }
    YdSrbOk(Srb);
    return;

malformed:
    YdSrbFailSense(Srb, SRB_STATUS_ERROR, 0x05, 0x26, 0x00);
}

/* ------------------------------------------------------------------ */
/* 读 / 写                                                             */
/* ------------------------------------------------------------------ */

static
BOOLEAN
YdHandleReadWrite(
    _Inout_ YD_UNIT *Unit,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ const UCHAR *Cdb,
    _In_ ULONG CdbLength,
    _In_ BOOLEAN IsWrite)
{
    ULONG64 lba = 0;
    ULONG blocks = 0;
    YD_GEOMETRY geometry;
    ULONG64 offset;
    KIRQL oldIrql;
    YD_PATH_MODE mode = YdPathSlot;

    if (!YdParseRw(Cdb, CdbLength, &lba, &blocks)) {
        YdSrbFailSense(Srb, SRB_STATUS_INVALID_REQUEST, 0x05, 0x24, 0x00);
        return TRUE;
    }

    YdUnitGetGeometry(Unit, &geometry);

    if ((ULONG64)blocks * geometry.SectorSize != Srb->DataTransferLength) {
        YdSrbFailSense(Srb, SRB_STATUS_INVALID_REQUEST, 0x05, 0x24, 0x00);
        return TRUE;
    }

    if (Srb->DataTransferLength == 0) {
        YdSrbOk(Srb);
        return TRUE;
    }

    if (IsWrite) {
        if (YdUnitEjectPending(Unit)) {
            /* 安全弹出期间的新写：ABORTED COMMAND，避免 classpnp 摘设备或重试。 */
            YdSrbFailSense(Srb, SRB_STATUS_ERROR, 0x0B, 0x00, 0x00);
            return TRUE;
        }
        if (geometry.ReadOnly) {
            YdSrbFailSense(Srb, SRB_STATUS_ERROR, 0x07, 0x27, 0x00);
            return TRUE;
        }
    }

    if (YdConsumeUa(Unit, Srb)) {
        return TRUE;
    }

    /* 先判定范围再乘 offset，避免回绕。 */
    if ((lba > geometry.SectorCount) ||
        ((ULONG64)blocks > geometry.SectorCount - lba)) {
        YdSrbFailSense(Srb, SRB_STATUS_ERROR, 0x05, 0x21, 0x00);
        return TRUE;
    }

    offset = lba * geometry.SectorSize;

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    mode = Unit->Mode;
    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    if (mode == YdPathPage) {
        NTSTATUS status = YdPageSubmit(Unit,
                                       Srb,
                                       offset,
                                       Srb->DataTransferLength,
                                       IsWrite);
        if (status == STATUS_PENDING) {
            /* worker 接管 SRB，异步完成。 */
            return FALSE;
        }
        if (status == STATUS_MEDIA_WRITE_PROTECTED) {
            YdSrbFailSense(Srb, SRB_STATUS_ERROR, 0x07, 0x27, 0x00);
        } else if (status == STATUS_DEVICE_BUSY) {
            YdSrbFailSense(Srb, SRB_STATUS_ERROR, 0x0B, 0x00, 0x00);
        } else {
            YdSrbSetStatus(Srb, status);
        }
        return TRUE;
    }

    /* 槽路径：队列接管完成；被拒绝时队列已经写好状态，这里只上报完成。 */
    if (IsWrite) {
        if (!YdWriteQueue(Unit, Srb, lba)) {
            YdSrbNotifyComplete(Unit->Adapter, Srb);
        }
    } else {
        if (!YdReadQueue(Unit, Srb, lba)) {
            YdSrbNotifyComplete(Unit->Adapter, Srb);
        }
    }
    return FALSE;
}

/* ------------------------------------------------------------------ */
/* START STOP UNIT / SYNCHRONIZE CACHE                                  */
/* ------------------------------------------------------------------ */

static
BOOLEAN
YdHandleSynchronizeCache(
    _Inout_ YD_UNIT *Unit,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb);

static
VOID
YdParseStartStopUnit(
    _In_ const UCHAR *Cdb,
    _Out_ YD_CDB_REQUEST *Request)
{
    BOOLEAN start = ((Cdb[4] & 0x01) != 0);
    BOOLEAN loej = ((Cdb[4] & 0x02) != 0);
    BOOLEAN noFlush = ((Cdb[4] & 0x04) != 0);

    Request->NoFlush = noFlush;

    if (loej && !start) {
        Request->Intent = YdCdbIntentEject;
    } else if (!loej && !start) {
        /* LoEj=0,Start=0：缓存刷新；NO_FLUSH 时没有事要做。 */
        Request->Intent = noFlush ? YdCdbIntentNoOp : YdCdbIntentFlush;
    } else {
        /* Start=1，无论 LoEj：虚拟介质没有装载/停转动作，直接成功。 */
        Request->Intent = YdCdbIntentStart;
    }
}

static
BOOLEAN
YdHandleStartStopUnit(
    _Inout_ YD_UNIT *Unit,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ const UCHAR *Cdb,
    _In_ ULONG CdbLength)
{
    YD_CDB_REQUEST request;

    if (CdbLength < 6) {
        YdSrbFailSense(Srb, SRB_STATUS_INVALID_REQUEST, 0x05, 0x24, 0x00);
        return TRUE;
    }

    YdParseStartStopUnit(Cdb, &request);

    switch (request.Intent) {
    case YdCdbIntentEject:
        /* IMMED=1 的弹出没有可报告的异步结果：直接拒绝，不进弹出流程。 */
        if ((Cdb[1] & 0x01) != 0) {
            YdSrbFailSense(Srb, SRB_STATUS_INVALID_REQUEST, 0x05, 0x24, 0x00);
            return TRUE;
        }
        return YdUnitBeginEject(Unit, Srb);

    case YdCdbIntentFlush:
        return YdHandleSynchronizeCache(Unit, Srb);

    case YdCdbIntentNoOp:
        if (!YdUnitIsPresent(Unit)) {
            YdSrbComplete(Unit->Adapter, Srb, STATUS_DEVICE_NOT_CONNECTED);
            return FALSE;
        }
        YdSrbOk(Srb);
        return TRUE;

    case YdCdbIntentStart:
    default:
        if (!YdUnitIsPresent(Unit)) {
            YdSrbComplete(Unit->Adapter, Srb, STATUS_DEVICE_NOT_CONNECTED);
            return FALSE;
        }
        YdSrbOk(Srb);
        return TRUE;
    }
}

static
BOOLEAN
YdHandleSynchronizeCache(
    _Inout_ YD_UNIT *Unit,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb)
{
    NTSTATUS status;

    if (!YdUnitIsPresent(Unit)) {
        YdSrbComplete(Unit->Adapter, Srb, STATUS_DEVICE_NOT_CONNECTED);
        return FALSE;
    }

    status = YdFlushSubmit(Unit, Srb);
    if (status != STATUS_PENDING) {
        YdSrbComplete(Unit->Adapter, Srb, status);
    }
    return FALSE;
}

/* ------------------------------------------------------------------ */
/* CDB 分发                                                            */
/* ------------------------------------------------------------------ */

/* 返回值约定：
     TRUE  = 状态已经写好，但 SRB 还没完成，由调用方发 RequestComplete；
     FALSE = 所有权已经交出（队列 / flush 作业），或者本函数内部已经完成过。 */
static BOOLEAN
YdHandleCdb(
    _Inout_ YD_UNIT *Unit,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ const UCHAR *Cdb,
    _In_ ULONG CdbLength)
{
    YD_GEOMETRY geometry;
    UCHAR opcode = Cdb[0];
    /* Standard CDB groups 0/1/2/4/5 use 6/10/10/16/12 bytes. */
    static const UCHAR minimum[8] = {6, 10, 10, 0, 16, 12, 0, 0};
    if (CdbLength < minimum[opcode >> 5] || (Srb->DataTransferLength && !Srb->DataBuffer)) {
        YdSrbFailSense(Srb, SRB_STATUS_INVALID_REQUEST, 0x05, 0x24, 0x00);
        return TRUE;
    }

    YdUnitGetGeometry(Unit, &geometry);

    /* REPORT LUNS 在无媒体时也要回答；START STOP UNIT 的弹出受理自己判定。 */
    if ((opcode != 0xA0) && (opcode != 0x1B) && !geometry.Present) {
        YdSrbComplete(Unit->Adapter, Srb, STATUS_DEVICE_NOT_CONNECTED);
        return FALSE;
    }

    switch (opcode) {
    case 0x00: /* TEST UNIT READY */
        if (YdConsumeUa(Unit, Srb)) {
            return TRUE;
        }
        YdSrbOk(Srb);
        return TRUE;

    case 0x03: /* REQUEST SENSE */
    {
        UCHAR data[18] = {0};
        data[0] = 0x70;
        data[7] = 10;
        if (Cdb[4] && Srb->DataTransferLength && YdUnitConsumeUa(Unit)) {
            data[2] = 0x06;     /* UNIT ATTENTION */
            data[12] = 0x28;
        }
        YdDataIn(Srb, Cdb[4], data, sizeof(data));
        return TRUE;
    }

    case 0x12: /* INQUIRY */
    {
        ULONG allocation = ((ULONG)Cdb[3] << 8) | Cdb[4];
        if (!(Cdb[1] & 0x01)) {
            YdInquiryStandard(Unit, Srb, allocation);
        } else if (Cdb[2] == 0x00) {
            YdInquiryVpdSupported(Srb, allocation);
        } else if (Cdb[2] == 0xB1) {
            YdInquiryVpdBlockCharacteristics(Srb, allocation);
        } else {
            YdSrbFailSense(Srb, SRB_STATUS_INVALID_REQUEST, 0x05, 0x24, 0x00);
        }
        return TRUE;
    }

    case 0x1A: /* MODE SENSE(6) */
    case 0x5A: /* MODE SENSE(10) */
        if (YdConsumeUa(Unit, Srb)) {
            return TRUE;
        }
        YdModeSense(Srb, Cdb, (BOOLEAN)(opcode == 0x5A), &geometry);
        return TRUE;

    case 0x15: /* MODE SELECT(6) */
    case 0x55: /* MODE SELECT(10) */
        YdModeSelect(Srb, Cdb, (BOOLEAN)(opcode == 0x55));
        return TRUE;

    case 0x1B: /* START STOP UNIT */
        return YdHandleStartStopUnit(Unit, Srb, Cdb, CdbLength);

    case 0x1E: /* ALLOW MEDIUM REMOVAL */
        YdSrbOk(Srb);
        return TRUE;

    case 0x25: /* READ CAPACITY(10) */
        if (YdConsumeUa(Unit, Srb)) {
            return TRUE;
        }
        YdReadCapacity10(Srb, &geometry);
        return TRUE;

    case 0x9E: /* READ CAPACITY(16) */
        if ((Cdb[1] & 0x1F) != 0x10) {
            YdSrbFailSense(Srb, SRB_STATUS_INVALID_REQUEST, 0x05, 0x24, 0x00);
            return TRUE;
        }
        if (YdConsumeUa(Unit, Srb)) {
            return TRUE;
        }
        YdReadCapacity16(Srb, &geometry, YdGetBe32(Cdb + 10));
        return TRUE;

    case 0x2F: /* VERIFY(10) */
    case 0x8F: /* VERIFY(16) */
        if (YdConsumeUa(Unit, Srb)) {
            return TRUE;
        }
        YdSrbOk(Srb);
        return TRUE;

    case 0x35: /* SYNCHRONIZE CACHE(10) */
        /*
         * byte1 is RelAddr(0), Immediate(1), Reserved(2-4), LUN(5-7). This
         * driver has no relative addressing, no immediate completion and only
         * LUN 0, so every bit must be zero.
         */
        if (Cdb[1] != 0) {
            YdSrbFailSense(Srb, SRB_STATUS_INVALID_REQUEST, 0x05, 0x24, 0x00);
            return TRUE;
        }
        return YdHandleSynchronizeCache(Unit, Srb);

    case 0x91: /* SYNCHRONIZE CACHE(16) */
        /*
         * byte1 is Reserved(0), Immediate(1), Reserved(2-7). Immediate is not
         * supported, so the whole byte must be zero. Checking only 0x1F would
         * miss the high reserved bits.
         */
        if (Cdb[1] != 0) {
            YdSrbFailSense(Srb, SRB_STATUS_INVALID_REQUEST, 0x05, 0x24, 0x00);
            return TRUE;
        }
        return YdHandleSynchronizeCache(Unit, Srb);

    case 0x08:
    case 0x28:
    case 0xA8:
    case 0x88:
        return YdHandleReadWrite(Unit, Srb, Cdb, CdbLength, FALSE);

    case 0x0A:
    case 0x2A:
    case 0xAA:
    case 0x8A:
        return YdHandleReadWrite(Unit, Srb, Cdb, CdbLength, TRUE);

    case 0xA0: /* REPORT LUNS：单单元，只回 LUN 0 */
    {
        UCHAR data[16] = {0};
        YdPutBe32(data, 8);     /* LunListLength */
        YdDataIn(Srb, YdGetBe32(Cdb + 6), data, sizeof(data));
        return TRUE;
    }

    default:
        YdSrbFailSense(Srb, SRB_STATUS_INVALID_REQUEST, 0x05, 0x24, 0x00);
        return TRUE;
    }
}

/* ------------------------------------------------------------------ */
/* StartIo                                                             */
/* ------------------------------------------------------------------ */

static
BOOLEAN
YdHandleExecuteScsi(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb)
{
    PSRBEX_DATA_SCSI_CDB16 exData;

    exData = (PSRBEX_DATA_SCSI_CDB16)YdSrbGetScsiExData(Srb, SrbExDataTypeScsiCdb16);
    if (exData == NULL) {
        YdSrbComplete(Adapter, Srb, STATUS_INVALID_DEVICE_REQUEST);
        return TRUE;
    }
    if (exData->Length < SRBEX_DATA_SCSI_CDB16_LENGTH) {
        YdSrbComplete(Adapter, Srb, STATUS_INVALID_DEVICE_REQUEST);
        return TRUE;
    }
    if ((exData->CdbLength == 0) || (exData->CdbLength > 16)) {
        YdSrbComplete(Adapter, Srb, STATUS_INVALID_PARAMETER);
        return TRUE;
    }

    if (!YdSrbGetAddress(Srb)) {
        YdSrbComplete(Adapter, Srb, STATUS_INVALID_PARAMETER);
        return TRUE;
    }

    if (YdHandleCdb(&Adapter->Unit, Srb, exData->Cdb, exData->CdbLength)) {
        YdSrbNotifyComplete(Adapter, Srb);
    }
    return TRUE;
}

/*
 * HwStartIo 只处理数据 SRB 与 PnP SRB。控制命令全部走直连 SubmitRoutine，
 * 这里没有 IOCTL_SCSI_MINIPORT 分支，也不在 SRB 路径上做控制命令的同步等待、
 * 映射或建线程。PnP 移除 SRB 的单元拆除要求 PASSIVE 上下文，见
 * docs/protocols/driver-app/io-lifecycle.md 的平台前提。
 */
BOOLEAN
YdScsiStartIo(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb)
{
    ULONG function;

    if (Srb->Function != SRB_FUNCTION_STORAGE_REQUEST_BLOCK) {
        YdSrbComplete(Adapter, Srb, STATUS_INVALID_DEVICE_REQUEST);
        return TRUE;
    }

    function = SrbGetSrbFunction(Srb);
    if ((function == SRB_FUNCTION_EXECUTE_SCSI || function == SRB_FUNCTION_FLUSH) &&
        (ReadAcquire(&Adapter->PowerEpoch) & 1)) {
        YdSrbComplete(Adapter, Srb, STATUS_DEVICE_BUSY);
        return TRUE;
    }

    switch (function) {
    case SRB_FUNCTION_EXECUTE_SCSI:
        return YdHandleExecuteScsi(Adapter, Srb);

    case SRB_FUNCTION_PNP:
        (VOID)YdAdapterPnp(Adapter, Srb);
        return TRUE;

    case SRB_FUNCTION_FLUSH:
    {
        NTSTATUS status = YdFlushSubmit(&Adapter->Unit, Srb);

        if (status != STATUS_PENDING) {
            YdSrbComplete(Adapter, Srb, status);
        }
        return TRUE;
    }

    case SRB_FUNCTION_ABORT_COMMAND:
    case SRB_FUNCTION_RESET_DEVICE:
    case SRB_FUNCTION_RESET_LOGICAL_UNIT:
    case SRB_FUNCTION_RESET_BUS:
        /* 虚拟设备：reset 表示链路慢，不取消健康写；正常完成。 */
        YdSrbComplete(Adapter, Srb, STATUS_SUCCESS);
        return TRUE;

    default:
        YdSrbComplete(Adapter, Srb, STATUS_INVALID_DEVICE_REQUEST);
        return TRUE;
    }
}
