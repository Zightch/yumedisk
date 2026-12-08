/*++
    control/media/section.c - resolve the CreateDisk section handle.

    The handle is a user-mode handle of the calling process and this code runs
    on the caller's thread at PASSIVE. Per the protocol there is no
    ProbeForRead/ProbeForWrite anywhere: the type is checked through
    ZwQueryObject and the reference is taken with ObReferenceObjectByHandle.
    The reference is held until the synchronous CreateDisk call returns, so
    the miniport can map the section before it can disappear.
--*/

#include <ntifs.h>

#include "../../core/defs.h"
#include "section.h"

static const WCHAR CONTROL_SECTION_TYPE_NAME[] = L"Section";

NTSTATUS
ControlMediaSectionReference(
    _In_ ULONG64 UserHandle,
    _Out_ PVOID *SectionObject)
{
    HANDLE handle;
    UCHAR typeBuffer[512];
    PUNICODE_STRING typeName;
    ULONG returnedLength = 0;
    PVOID object = NULL;
    NTSTATUS status;

    *SectionObject = NULL;

    if (UserHandle == 0) {
        return STATUS_SUCCESS;
    }

    handle = (HANDLE)(ULONG_PTR)UserHandle;

    RtlZeroMemory(typeBuffer, sizeof(typeBuffer));
    typeName = (PUNICODE_STRING)typeBuffer;

    status = ZwQueryObject(handle,
                           ObjectTypeInformation,
                           typeBuffer,
                           sizeof(typeBuffer),
                           &returnedLength);
    if (!NT_SUCCESS(status)) {
        return STATUS_INVALID_HANDLE;
    }

    if ((typeName->Buffer == NULL) ||
        (typeName->Length !=
         (sizeof(CONTROL_SECTION_TYPE_NAME) - sizeof(WCHAR))) ||
        !RtlEqualMemory(typeName->Buffer,
                        CONTROL_SECTION_TYPE_NAME,
                        sizeof(CONTROL_SECTION_TYPE_NAME) - sizeof(WCHAR))) {
        return STATUS_INVALID_HANDLE;
    }

    status = ObReferenceObjectByHandle(handle,
                                       SECTION_MAP_READ | SECTION_MAP_WRITE,
                                       NULL,
                                       UserMode,
                                       &object,
                                       NULL);
    if (!NT_SUCCESS(status)) {
        return STATUS_INVALID_HANDLE;
    }

    *SectionObject = object;
    return STATUS_SUCCESS;
}

VOID
ControlMediaSectionRelease(
    _In_ PVOID SectionObject)
{
    if (SectionObject != NULL) {
        ObDereferenceObject(SectionObject);
    }
}
