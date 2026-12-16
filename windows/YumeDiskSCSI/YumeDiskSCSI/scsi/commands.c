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
    SrbSetSrbStatus(Srb, SRB_STATUS_DATA_OVERRUN);
    SrbSetScsiStatus(Srb, YD_SCSI_STATUS_GOOD);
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
    data[0] = 0x00;
    data[1] = 0x00;             /* Page code 0x00, supported pages */
    data[3] = 2;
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

    /*
     * Some storage stacks probe READ CAPACITY(16) with an 8-byte allocation
     * length (only the last LBA); the standard 32-byte response then looks
     * like an overrun and the disk never gets a size. Fill what fits and
     * report success for any length that can hold the last LBA.
     */
    if (Srb->DataTransferLength < 8) {
        YdSrbOverrun(Srb);
        return;
    }

    length = Srb->DataTransferLength;
    if (length > 64) {
        length = 64;
    }

    maxLba = (Geometry->SectorCount > 0) ? (Geometry->SectorCount - 1) : 0;

    data = (PUCHAR)Srb->DataBuffer;
    RtlZeroMemory(data, length);
    YdPutBe64(data, maxLba);
    if (length >= 12) {
        YdPutBe32(data + 8, Geometry->SectorSize);
    }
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
        data[0] = 0x70;
        if (used >= 8) {
            data[7] = (UCHAR)(used - 8);
        }
        if (YdUnitConsumeUa(Unit)) {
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
            YdInquiryStandard(Unit, Srb);
        }
        return TRUE;

    case 0x1A: /* MODE SENSE(6) */
    case 0x5A: /* MODE SENSE(10) */
        if (CdbLength < 6) {
            YdSrbFailSense(Srb, SRB_STATUS_INVALID_REQUEST, 0x05, 0x24, 0x00);
            return TRUE;
        }
        if (YdConsumeUa(Unit, Srb)) {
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
        if ((CdbLength < 16) || ((Cdb[1] & 0x1F) != 0x10)) {
            YdSrbFailSense(Srb, SRB_STATUS_INVALID_REQUEST, 0x05, 0x24, 0x00);
            return TRUE;
        }
        if (YdConsumeUa(Unit, Srb)) {
            return TRUE;
        }
        YdReadCapacity16(Srb, &geometry);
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
        if ((CdbLength < 10) || (Cdb[1] != 0)) {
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
        if ((CdbLength < 16) || (Cdb[1] != 0)) {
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
        PUCHAR data = (PUCHAR)Srb->DataBuffer;

        if ((data == NULL) || (Srb->DataTransferLength < 16)) {
            YdSrbOverrun(Srb);
            return TRUE;
        }
        RtlZeroMemory(data, 16);
        YdPutBe32(data, 8);     /* LunListLength */
        YdSrbOk(Srb);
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
