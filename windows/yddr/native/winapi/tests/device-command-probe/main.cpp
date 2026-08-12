#include "correlation/pending_table.h"
#include "domain/file_device/device_command.h"

#include <windows.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {

using yddr::winapi::PendingOperation;
using yddr::winapi::PendingTable;
using yddr::winapi::file_device::DeviceCommand;
using yddr::winapi::file_device::apply_device_command;
using yddr::winapi::file_device::kYumeDiskAppCommandControlCode;
using yddr::winapi::file_device::kYumeDiskHeaderBytes;
using yddr::winapi::file_device::safe_read_yumedisk_command;

bool check(bool condition, const char* expression, int line) {
    if (!condition) {
        std::fprintf(stderr, "device command probe failed at line %d: %s\n", line, expression);
    }
    return condition;
}

#define YDDR_CHECK(expression) \
    do { \
        if (!check((expression), #expression, __LINE__)) { \
            return 1; \
        } \
    } while (false)

std::array<uint8_t, kYumeDiskHeaderBytes> header_with_command(uint32_t command) {
    std::array<uint8_t, kYumeDiskHeaderBytes> header{};
    std::memcpy(header.data() + sizeof(uint32_t), &command, sizeof(command));
    return header;
}

} // namespace

int main() {
    const auto heartbeat_header = header_with_command(6);
    const DeviceCommand heartbeat = safe_read_yumedisk_command(
        kYumeDiskAppCommandControlCode,
        heartbeat_header.data(),
        static_cast<uint32_t>(heartbeat_header.size()));
    YDDR_CHECK(heartbeat.present && heartbeat.value == 6);

    const auto unknown_header = header_with_command(0xDEADBEEF);
    const DeviceCommand unknown = safe_read_yumedisk_command(
        kYumeDiskAppCommandControlCode,
        unknown_header.data(),
        static_cast<uint32_t>(unknown_header.size()));
    YDDR_CHECK(unknown.present && unknown.value == 0xDEADBEEF);
    YDDR_CHECK(!safe_read_yumedisk_command(
        kYumeDiskAppCommandControlCode,
        heartbeat_header.data(),
        kYumeDiskHeaderBytes - 1).present);
    YDDR_CHECK(!safe_read_yumedisk_command(
        kYumeDiskAppCommandControlCode,
        reinterpret_cast<const void*>(uintptr_t{1}),
        kYumeDiskHeaderBytes).present);
    YDDR_CHECK(!safe_read_yumedisk_command(
        0,
        heartbeat_header.data(),
        static_cast<uint32_t>(heartbeat_header.size())).present);

    YddrWinApiEvent synchronous{};
    apply_device_command(&synchronous, heartbeat);
    YDDR_CHECK(synchronous.device_command == 6);
    YDDR_CHECK((synchronous.flags & YDDR_WINAPI_EVENT_FLAG_DEVICE_COMMAND) != 0);

    PendingTable pending;
    PendingOperation operation{};
    operation.generation = 7;
    operation.key = 0x1000;
    operation.completion_key = 0x2000;
    operation.api = YDDR_WINAPI_API_NT_DEVICE_IO_CONTROL_FILE;
    operation.control_code = kYumeDiskAppCommandControlCode;
    operation.device_command = unknown.value;
    operation.has_device_command = unknown.present;
    YDDR_CHECK(pending.add(operation) != 0);
    PendingOperation completed{};
    YDDR_CHECK(pending.take_completion(7, operation.completion_key, &completed));
    YddrWinApiEvent completion{};
    apply_device_command(
        &completion,
        DeviceCommand{completed.device_command, completed.has_device_command});
    YDDR_CHECK(completion.device_command == unknown.value);
    YDDR_CHECK((completion.flags & YDDR_WINAPI_EVENT_FLAG_DEVICE_COMMAND) != 0);
    YDDR_CHECK(pending.depth() == 0);

    PendingOperation cancel_by_key{};
    cancel_by_key.generation = 8;
    cancel_by_key.key = 0x3000;
    cancel_by_key.completion_key = 0x4000;
    cancel_by_key.object = 0x5000;
    cancel_by_key.thread_id = 11;
    cancel_by_key.api = YDDR_WINAPI_API_DEVICE_IO_CONTROL;
    YDDR_CHECK(pending.add(cancel_by_key) != 0);
    PendingOperation linked{};
    YDDR_CHECK(pending.mark_cancellation_by_key(8, 0x4000, &linked) == 1);
    YDDR_CHECK(linked.cancellation_requested);
    YDDR_CHECK(pending.take_completion(8, 0x4000, &completed));
    YDDR_CHECK(completed.cancellation_requested);

    PendingOperation first_object{};
    first_object.generation = 9;
    first_object.key = 0x6000;
    first_object.object = 0x7000;
    first_object.thread_id = 21;
    PendingOperation second_object = first_object;
    second_object.key = 0x6001;
    second_object.thread_id = 22;
    YDDR_CHECK(pending.add(first_object) != 0);
    YDDR_CHECK(pending.add(second_object) != 0);
    YDDR_CHECK(pending.mark_cancellation_by_object(9, 0x7000, 21, &linked) == 1);
    YDDR_CHECK(linked.thread_id == 21 && linked.cancellation_requested);
    YDDR_CHECK(pending.mark_cancellation_by_object(9, 0x7000, 0, &linked) == 2);
    YDDR_CHECK(pending.take(9, 0x6000, &completed));
    YDDR_CHECK(completed.cancellation_requested);
    YDDR_CHECK(pending.take(9, 0x6001, &completed));
    YDDR_CHECK(completed.cancellation_requested);
    YDDR_CHECK(pending.depth() == 0);
    return 0;
}
