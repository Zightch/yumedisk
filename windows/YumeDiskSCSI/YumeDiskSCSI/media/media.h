#pragma once

#include "../core/defs.h"

NTSTATUS YdMediaMapView(
    _Inout_ YD_UNIT *Unit,
    _In_ PVOID Section,
    _In_ ULONG64 Size,
    _Out_ YD_VIEW *View);
VOID YdMediaUnmapView(_Inout_ YD_VIEW *View);
NTSTATUS YdPageStart(_Inout_ YD_UNIT *Unit);
VOID YdPageStop(_Inout_ YD_UNIT *Unit);
/* 准入并入队时返回 STATUS_PENDING，SRB 由 page worker 异步完成；
   其余返回值表示未入队，调用方立即按该状态完成。 */
NTSTATUS YdPageSubmit(
    _Inout_ YD_UNIT *Unit,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ ULONG64 Offset,
    _In_ ULONG Length,
    _In_ BOOLEAN IsWrite);
