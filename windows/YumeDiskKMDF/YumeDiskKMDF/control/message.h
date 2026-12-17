#pragma once

#include "../core/defs.h"

PVOID
ControlMessageAllocate(
    _In_ ULONG MessageSize);

VOID
ControlMessageFree(
    _In_ PVOID Buffer);

PYUMEDISK_MESSAGE
ControlMessageAt(
    _In_ PVOID Buffer);

VOID
ControlMessageInit(
    _Inout_ PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _In_ ULONG Command,
    _In_ ULONGLONG SessionId,
    _In_ ULONG DiskHandle,
    _In_ ULONG PayloadLength);

/*
 * 短命令应答：把 48 字节线协议头写进 Output，IOCTL 本身以 STATUS_SUCCESS 完成，
 * 命令结果放在 Header.Status。成功和失败都走线协议头：IOCTL 本身失败会把
 * NTSTATUS 压成 Win32 错误，上层只能拿到 UNSUCCESSFUL，看不到具体原因。
 * Output 由 IOCTL 入口在产生任何副作用之前取好，这里不再取输出缓冲。
 * EchoDiskHandle 为 FALSE 时不写 Header.DiskHandle（RemoveAllDisks 没有盘句柄）。
 */
VOID ControlMessagePrepareShort(_In_ PCONTROL_SESSION Session, _In_ PYUMEDISK_MESSAGE Input,
                                _In_ PVOID Output, _In_ BOOLEAN EchoDiskHandle);
VOID ControlMessageFinishShort(_In_ WDFREQUEST Request, _In_ PVOID Output, _In_ NTSTATUS Status);
VOID
ControlMessageCompleteShort(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input,
    _In_ PVOID Output,
    _In_ BOOLEAN EchoDiskHandle,
    _In_ NTSTATUS Status);

NTSTATUS
ControlMessageValidateEnvelope(
    _In_ const YUMEDISK_HEADER *Header,
    _In_ ULONG InputLength,
    _Out_ PULONG PayloadLength);

/*
 * Map the application's output buffer (METHOD_OUT_DIRECT) into system space.
 * The returned address is only dereferenced on the submitting thread.
 */
NTSTATUS
ControlMessageRetrieveOutputMapping(
    _In_ WDFREQUEST Request,
    _Out_ PVOID *SystemAddress,
    _Out_ PULONG Capacity);
