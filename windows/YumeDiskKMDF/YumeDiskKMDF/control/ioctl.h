#pragma once

#include "../core/defs.h"

VOID
ControlEvtIoDeviceControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode);

/* 临时诊断（排查结束后删除）。 */
VOID
CtlTrace(
    _In_z_ const char *Tag,
    _In_ ULONG A,
    _In_ ULONG B);
