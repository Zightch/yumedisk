#pragma once

#include "../core/defs.h"

VOID
ControlEvtFileCreate(
    _In_ WDFDEVICE Device,
    _In_ WDFREQUEST Request,
    _In_ WDFFILEOBJECT FileObject);

VOID
ControlEvtFileCleanup(
    _In_ WDFFILEOBJECT FileObject);

VOID
ControlEvtFileClose(
    _In_ WDFFILEOBJECT FileObject);
