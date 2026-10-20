#pragma once

#include "..\..\core\defs.h"

/* Resolve the section handle in YUMEDISK_CREATE_DISK.MediaSection to a
   referenced section object and write that pointer back into the payload for
   the miniport. The caller releases the reference after the synchronous
   create call returns; the miniport maps the view while the reference is
   held. */
NTSTATUS
ControlMediaSectionPrepare(
    _Inout_ PYUMEDISK_CREATE_DISK Request,
    _Outptr_opt_result_nullonfailure_ PVOID* SectionObject
);

VOID
ControlMediaSectionRelease(
    _In_opt_ PVOID SectionObject
);
