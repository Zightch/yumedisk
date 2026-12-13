#pragma once

#include "../../core/defs.h"

/*
 * Resolve the page-path media section. The handle is the caller's user-mode
 * handle and this runs on the caller's thread at PASSIVE. The type is checked
 * through ZwQueryObject, the granted access against ReadOnly through
 * ObReferenceObjectByHandle, the section size through ZwQuerySection, and the
 * reference is held until ConfigureUnit returns.
 */
NTSTATUS
ControlSectionReference(
    _In_ ULONG64 UserHandle,
    _In_ ULONGLONG DiskSizeBytes,
    _In_ BOOLEAN ReadOnly,
    _Out_ PVOID *SectionObject);

VOID
ControlSectionRelease(
    _In_ PVOID SectionObject);
