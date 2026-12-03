#include "inject.h"

#if DBG
BOOLEAN
ControlCloseTestOverrideTimeout(
    _Out_ ULONG* TimeoutMs
)
{
    RTL_QUERY_REGISTRY_TABLE table[2];
    ULONG value;
    NTSTATUS status;

    if (TimeoutMs == NULL) {
        return FALSE;
    }

    value = 0u;
    RtlZeroMemory(table, sizeof(table));
    table[0].Flags = RTL_QUERY_REGISTRY_DIRECT | RTL_QUERY_REGISTRY_REQUIRED;
    table[0].Name = L"TestCloseTimeoutMs";
    table[0].EntryContext = &value;
    table[0].DefaultType = REG_DWORD;
    table[0].DefaultData = &value;
    table[0].DefaultLength = sizeof(value);

    status = RtlQueryRegistryValues(
        RTL_REGISTRY_SERVICES,
        L"YumeDiskKMDF\\Parameters",
        table,
        NULL,
        NULL);
    if (!NT_SUCCESS(status)) {
        return FALSE;
    }

    if (value > 60000u) {
        value = 60000u;
    }
    *TimeoutMs = value;
    return TRUE;
}

BOOLEAN
ControlCloseTestDropSlotRelease(
    VOID
)
{
    RTL_QUERY_REGISTRY_TABLE table[2];
    ULONG value;
    NTSTATUS status;

    value = 0u;
    RtlZeroMemory(table, sizeof(table));
    table[0].Flags = RTL_QUERY_REGISTRY_DIRECT | RTL_QUERY_REGISTRY_REQUIRED;
    table[0].Name = L"TestDropSlotRelease";
    table[0].EntryContext = &value;
    table[0].DefaultType = REG_DWORD;
    table[0].DefaultData = &value;
    table[0].DefaultLength = sizeof(value);

    status = RtlQueryRegistryValues(
        RTL_REGISTRY_SERVICES,
        L"YumeDiskKMDF\\Parameters",
        table,
        NULL,
        NULL);
    if (!NT_SUCCESS(status)) {
        return FALSE;
    }

    return value != 0u;
}
#endif
