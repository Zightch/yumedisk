/* ntifs.h has to come first: it sets _NTIFS_INCLUDED_ before pulling in
   ntddk.h, which makes wdm.h use the matching PEPROCESS/PETHREAD typedefs. */
#include <ntifs.h>

#include "section.h"

#define CONTROL_SECTION_TYPE_NAME L"Section"

NTSTATUS
ControlMediaSectionPrepare(
    _Inout_ PYUMEDISK_CREATE_DISK Request,
    _Outptr_opt_result_nullonfailure_ PVOID* SectionObject
)
{
    UCHAR typeBuffer[sizeof(PUBLIC_OBJECT_TYPE_INFORMATION) + 64];
    PPUBLIC_OBJECT_TYPE_INFORMATION typeInfo;
    PVOID object;
    HANDLE handle;
    ULONG returned;
    NTSTATUS status;

    *SectionObject = NULL;
    handle = (HANDLE)(ULONG_PTR)Request->MediaSection;
    if (handle == NULL) {
        return STATUS_SUCCESS;
    }

    /* The payload comes from the app, so the object behind the handle is
       checked before it reaches the miniport, which maps whatever it is
       given. */
    status = ZwQueryObject(
        handle,
        ObjectTypeInformation,
        typeBuffer,
        sizeof(typeBuffer),
        &returned);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    typeInfo = (PPUBLIC_OBJECT_TYPE_INFORMATION)typeBuffer;
    if (typeInfo->TypeName.Length != (sizeof(CONTROL_SECTION_TYPE_NAME) - sizeof(WCHAR)) ||
        RtlCompareMemory(
            typeInfo->TypeName.Buffer,
            CONTROL_SECTION_TYPE_NAME,
            typeInfo->TypeName.Length) != typeInfo->TypeName.Length) {
        return STATUS_INVALID_HANDLE;
    }

    status = ObReferenceObjectByHandle(
        handle,
        SECTION_MAP_READ | SECTION_MAP_WRITE,
        NULL,
        UserMode,
        &object,
        NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    *SectionObject = object;
    Request->MediaSection = (ULONGLONG)(ULONG_PTR)object;
    return STATUS_SUCCESS;
}

VOID
ControlMediaSectionRelease(
    _In_opt_ PVOID SectionObject
)
{
    if (SectionObject != NULL) {
        ObDereferenceObject(SectionObject);
    }
}
