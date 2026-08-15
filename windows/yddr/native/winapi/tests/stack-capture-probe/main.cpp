#include "runtime/stack_capture.h"

#include <windows.h>

#include <array>
#include <cstdint>
#include <cstdio>

namespace {

USHORT WINAPI empty_primary(ULONG, ULONG, PVOID*, PULONG) {
    return 0;
}

__declspec(noinline) uint32_t capture_from_probe(std::array<uint64_t, 32>* frames) {
    const uint32_t count = yddr::winapi::capture_stack(
        empty_primary,
        2,
        frames->data(),
        static_cast<uint32_t>(frames->size()));
    volatile uint32_t preserve_frame = count;
    return preserve_frame;
}

} // namespace

int main() {
    std::array<uint64_t, 32> frames{};
    const uint32_t count = capture_from_probe(&frames);
    if (count == 0) {
        std::fputs("forced stack fallback returned no frames\n", stderr);
        return 1;
    }
    HMODULE executable = GetModuleHandleW(nullptr);
    bool includes_caller_module = false;
    for (uint32_t index = 0; index < count; ++index) {
        HMODULE module = nullptr;
        if (GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                    GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(frames[index]),
                &module) != FALSE &&
            module == executable) {
            includes_caller_module = true;
            break;
        }
    }
    if (!includes_caller_module) {
        std::fputs("forced stack fallback did not reach the caller module\n", stderr);
        return 1;
    }
    return 0;
}
