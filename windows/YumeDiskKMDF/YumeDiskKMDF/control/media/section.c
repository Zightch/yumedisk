/*++
    control/media/section.c - resolve and validate the CreateDisk section.

    The application declares the page path through CreateDisk.Flags; only then
    is MediaSection interpreted. The section must be a Section object with
    read and write access and its size must cover the disk. The slot path
    never reaches this file: MediaSection is neither parsed nor validated and
    is written as zero in ConfigureUnit.
--*/

#include <ntifs.h>

#include "../../core/defs.h"
#include "section.h"

static const WCHAR CONTROL_SECTION_TYPE_NAME[] = L"Section";

/* SECTION_INFORMATION_CLASS.SectionBasicInformation */
#define CONTROL_SECTION_BASIC_INFORMATION_CLASS 0u

typedef struct _CONTROL_SECTION_BASIC_INFORMATION {
    PVOID BaseAddress;
    ULONG AllocationAttributes;
    LARGE_INTEGER MaximumSize;
} CONTROL_SECTION_BASIC_INFORMATION;

NTSYSAPI
NTSTATUS
NTAPI
ZwQuerySection(
    _In_ HANDLE SectionHandle,
    _In_ ULONG SectionInformationClass,
    _Out_writes_bytes_(SectionInformationLength) PVOID SectionInformation,
    _In_ SIZE_T SectionInformationLength,
    _Out_opt_ PSIZE_T ReturnLength);

NTSTATUS
ControlSectionReference(
    _In_ ULONG64 UserHandle,
    _In_ ULONGLONG DiskSizeBytes,
    _Out_ PVOID *SectionObject)
{
    HANDLE handle;
    UCHAR typeBuffer[512];
    PUNICODE_STRING typeName;
    ULONG returnedLength = 0;
    CONTROL_SECTION_BASIC_INFORMATION basic;
    SIZE_T basicLength = 0;
    PVOID object = NULL;
    NTSTATUS status;

    *SectionObject = NULL;

    if (UserHandle == 0) {
        return STATUS_INVALID_HANDLE;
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

    RtlZeroMemory(&basic, sizeof(basic));
    status = ZwQuerySection(handle,
                            CONTROL_SECTION_BASIC_INFORMATION_CLASS,
                            &basic,
                            sizeof(basic),
                            &basicLength);
    if (!NT_SUCCESS(status) || (basicLength < sizeof(basic))) {
        return STATUS_INVALID_HANDLE;
    }
    if ((basic.MaximumSize.QuadPart <= 0) ||
        ((ULONGLONG)basic.MaximumSize.QuadPart < DiskSizeBytes)) {
        return STATUS_BUFFER_TOO_SMALL;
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
ControlSectionRelease(
    _In_ PVOID SectionObject)
{
    if (SectionObject != NULL) {
        ObDereferenceObject(SectionObject);
    }
}
