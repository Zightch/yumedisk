#pragma once

#include "../../core/defs.h"

/*
 * Resolve the user-mode section handle carried by CreateDisk into a
 * referenced SECTION_OBJECT. The reference is held across the synchronous
 * miniport call and dropped by ControlMediaSectionRelease afterwards.
 * There is deliberately no ProbeForRead/ProbeForWrite anywhere on this path.
 */
NTSTATUS
ControlMediaSectionReference(
    _In_ ULONG64 UserHandle,
    _Out_ PVOID *SectionObject);

VOID
ControlMediaSectionRelease(
    _In_ PVOID SectionObject);
