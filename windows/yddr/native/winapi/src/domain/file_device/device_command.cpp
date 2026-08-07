#include "domain/file_device/device_command.h"

#include <windows.h>

#include <cstring>

namespace yddr::winapi::file_device {

DeviceCommand safe_read_yumedisk_command(
    uint32_t control_code,
    const void* input,
    uint32_t input_bytes) noexcept {
    if (control_code != kYumeDiskAppCommandControlCode || input == nullptr ||
        input_bytes < kYumeDiskHeaderBytes) {
        return DeviceCommand{};
    }
    DeviceCommand command{};
    __try {
        const auto* bytes = static_cast<const uint8_t*>(input);
        std::memcpy(&command.value, bytes + sizeof(uint32_t), sizeof(command.value));
        command.present = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return DeviceCommand{};
    }
    return command;
}

void apply_device_command(
    YddrWinApiEvent* event,
    DeviceCommand command) noexcept {
    if (event == nullptr || !command.present) {
        return;
    }
    event->device_command = command.value;
    event->flags |= YDDR_WINAPI_EVENT_FLAG_DEVICE_COMMAND;
}

} // namespace yddr::winapi::file_device
