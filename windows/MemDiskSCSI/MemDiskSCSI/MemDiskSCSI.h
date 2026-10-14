#pragma once

#include <ntddk.h>
#include <storport.h>
#include <ntddscsi.h>
#include <ntddstor.h>

#define MEMDISK_SIZE_BYTES (1024ull * 1024ull * 1024ull)
#define MEMDISK_SECTOR_SIZE 512u
#define MEMDISK_MAX_TARGETS 1u
#define MEMDISK_TAG 'dMmM'

typedef struct _MEMDISK_DEVICE_CONTEXT {
    PUCHAR Buffer;
    UINT64 Size;
    UINT64 SectorCount;
    ULONG SectorSize;
} MEMDISK_DEVICE_CONTEXT, *PMEMDISK_DEVICE_CONTEXT;

NTSTATUS
MemDiskDriverEntry(
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PUNICODE_STRING RegistryPath
);
