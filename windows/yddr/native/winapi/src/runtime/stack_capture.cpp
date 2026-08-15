#include "runtime/stack_capture.h"

#include <algorithm>

namespace yddr::winapi {
namespace {

uint32_t capture_stack_fallback(uint64_t* frames, uint32_t capacity) noexcept {
    CONTEXT context{};
    RtlCaptureContext(&context);
    uint32_t count = 0;
    uint32_t skip = 2;
    __try {
        while (context.Rip != 0 && count < capacity) {
            DWORD64 image_base = 0;
            PRUNTIME_FUNCTION function = RtlLookupFunctionEntry(
                context.Rip,
                &image_base,
                nullptr);
            if (function != nullptr) {
                PVOID handler_data = nullptr;
                DWORD64 establisher_frame = 0;
                RtlVirtualUnwind(
                    UNW_FLAG_NHANDLER,
                    image_base,
                    context.Rip,
                    function,
                    &context,
                    &handler_data,
                    &establisher_frame,
                    nullptr);
            } else {
                if (context.Rsp == 0) {
                    break;
                }
                context.Rip = *reinterpret_cast<const DWORD64*>(context.Rsp);
                context.Rsp += sizeof(DWORD64);
            }
            if (context.Rip == 0) {
                break;
            }
            if (skip != 0) {
                --skip;
                continue;
            }
            frames[count++] = context.Rip;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return count;
    }
    return count;
}

} // namespace

uint32_t capture_stack(
    StackCaptureFunction primary,
    uint32_t primary_skip,
    uint64_t* frames,
    uint32_t capacity) noexcept {
    static_assert(sizeof(uintptr_t) == sizeof(uint64_t), "yddr-winapi requires x64");
    if (frames == nullptr || capacity == 0) {
        return 0;
    }
    if (primary != nullptr) {
        ULONG hash = 0;
        const USHORT count = primary(
            primary_skip,
            capacity,
            reinterpret_cast<PVOID*>(frames),
            &hash);
        if (count != 0) {
            return std::min<uint32_t>(count, capacity);
        }
    }
    return capture_stack_fallback(frames, capacity);
}

} // namespace yddr::winapi
