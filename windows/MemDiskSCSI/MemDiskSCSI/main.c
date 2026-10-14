#include "MemDiskSCSI.h"

NTSTATUS
DriverEntry(
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PUNICODE_STRING RegistryPath
)
{
    return MemDiskDriverEntry(DriverObject, RegistryPath);
}
