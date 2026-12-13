/*++
    control/media/section.c - resolve and validate the CreateDisk section.

    The application declares the page path through CreateDisk.Flags; only then
    is MediaSection interpreted. The section must be a Section object whose
    granted access covers the disk mode: a read-only disk needs
    SECTION_MAP_READ, a writable disk needs SECTION_MAP_READ | SECTION_MAP_WRITE.
    Its size must also cover the disk. The slot path never reaches this file:
    MediaSection is neither parsed nor validated and is written as zero in
    ConfigureUnit.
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
    _In_ BOOLEAN ReadOnly,
    _Out_ PVOID *SectionObject)
{
    HANDLE handle;
    HANDLE kernelHandle = NULL;
    UCHAR typeBuffer[512];
    PUNICODE_STRING typeName;
    ULONG returnedLength = 0;
    CONTROL_SECTION_BASIC_INFORMATION basic;
    SIZE_T basicLength = 0;
    ACCESS_MASK desiredAccess;
    PVOID object = NULL;
    NTSTATUS status;

    *SectionObject = NULL;

    if (UserHandle == 0) {
        return STATUS_INVALID_HANDLE;
    }

    handle = (HANDLE)(ULONG_PTR)UserHandle;

    /*
     * Duplicate first and do every check on the duplicate. A user thread that
     * closes and reuses the original handle value can no longer change what
     * the later type/size check and the final reference point at.
     */
    status = ZwDuplicateObject(NtCurrentProcess(),
                               handle,
                               NtCurrentProcess(),
                               &kernelHandle,
                               0,
                               0,
                               DUPLICATE_SAME_ACCESS);
    if (!NT_SUCCESS(status)) {
        return STATUS_INVALID_HANDLE;
    }

    RtlZeroMemory(typeBuffer, sizeof(typeBuffer));
    typeName = (PUNICODE_STRING)typeBuffer;

    status = ZwQueryObject(kernelHandle,
                           ObjectTypeInformation,
                           typeBuffer,
                           sizeof(typeBuffer),
                           &returnedLength);
    if (!NT_SUCCESS(status)) {
        status = STATUS_INVALID_HANDLE;
        goto done;
    }

    if ((typeName->Buffer == NULL) ||
        (typeName->Length !=
         (sizeof(CONTROL_SECTION_TYPE_NAME) - sizeof(WCHAR))) ||
        !RtlEqualMemory(typeName->Buffer,
                        CONTROL_SECTION_TYPE_NAME,
                        sizeof(CONTROL_SECTION_TYPE_NAME) - sizeof(WCHAR))) {
        status = STATUS_INVALID_HANDLE;
        goto done;
    }

    RtlZeroMemory(&basic, sizeof(basic));
    status = ZwQuerySection(kernelHandle,
                            CONTROL_SECTION_BASIC_INFORMATION_CLASS,
                            &basic,
                            sizeof(basic),
                            &basicLength);
    if (!NT_SUCCESS(status) || (basicLength < sizeof(basic))) {
        status = STATUS_INVALID_HANDLE;
        goto done;
    }
    if ((basic.MaximumSize.QuadPart <= 0) ||
        ((ULONGLONG)basic.MaximumSize.QuadPart < DiskSizeBytes)) {
        status = STATUS_BUFFER_TOO_SMALL;
        goto done;
    }

    desiredAccess = SECTION_MAP_READ;
    if (!ReadOnly) {
        desiredAccess |= SECTION_MAP_WRITE;
    }

    /*
     * UserMode makes ObReferenceObjectByHandle enforce the duplicated handle's
     * granted access. KernelMode skips the check and would let a read-only
     * section back a writable disk.
     */
    status = ObReferenceObjectByHandle(kernelHandle,
                                       desiredAccess,
                                       NULL,
                                       UserMode,
                                       &object,
                                       NULL);
    if (!NT_SUCCESS(status)) {
        goto done;
    }

    *SectionObject = object;
    status = STATUS_SUCCESS;

done:
    ZwClose(kernelHandle);
    return status;
}

VOID
ControlSectionRelease(
    _In_ PVOID SectionObject)
{
    if (SectionObject != NULL) {
        ObDereferenceObject(SectionObject);
    }
}
