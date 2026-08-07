#pragma once

#include "yddr_winapi.h"

#include <cstdint>

namespace yddr::winapi::file_device {

inline constexpr uint32_t kYumeDiskAppCommandControlCode = 0x00222402;
inline constexpr uint32_t kYumeDiskHeaderBytes = 48;

struct DeviceCommand {
    uint32_t value = 0;
    bool present = false;
};

DeviceCommand safe_read_yumedisk_command(
    uint32_t control_code,
    const void* input,
    uint32_t input_bytes) noexcept;

void apply_device_command(
    YddrWinApiEvent* event,
    DeviceCommand command) noexcept;

} // namespace yddr::winapi::file_device
