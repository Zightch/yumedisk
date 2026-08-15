#pragma once

#include <windows.h>

#include <cstdint>

namespace yddr::winapi {

using StackCaptureFunction = USHORT(WINAPI*)(ULONG, ULONG, PVOID*, PULONG);

uint32_t capture_stack(
    StackCaptureFunction primary,
    uint32_t primary_skip,
    uint64_t* frames,
    uint32_t capacity) noexcept;

} // namespace yddr::winapi
