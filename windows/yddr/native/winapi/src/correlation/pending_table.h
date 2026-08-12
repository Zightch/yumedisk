#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace yddr::winapi {

struct PendingOperation {
    uint64_t generation = 0;
    uint64_t correlation_id = 0;
    uintptr_t key = 0;
    uintptr_t completion_key = 0;
    uintptr_t object = 0;
    uintptr_t wait_object = 0;
    uint16_t api = 0;
    uint64_t submitted_qpc = 0;
    uint32_t requested_bytes = 0;
    uint32_t control_code = 0;
    uint32_t device_command = 0;
    uint32_t thread_id = 0;
    bool has_device_command = false;
    bool cancellation_requested = false;
};

class PendingTable final {
public:
    static constexpr size_t kCapacity = 2048;

    PendingTable() noexcept;

    PendingTable(const PendingTable&) = delete;
    PendingTable& operator=(const PendingTable&) = delete;

    uint64_t add(PendingOperation operation) noexcept;
    bool take(uint64_t generation, uintptr_t key, PendingOperation* operation) noexcept;
    bool take_completion(
        uint64_t generation,
        uintptr_t completion_key,
        PendingOperation* operation) noexcept;
    bool mark_cancellation_requested(
        uint64_t generation,
        uintptr_t key,
        uint16_t api,
        uint32_t control_code,
        PendingOperation* operation) noexcept;
    uint32_t mark_cancellation_by_key(
        uint64_t generation,
        uintptr_t key,
        PendingOperation* operation) noexcept;
    uint32_t mark_cancellation_by_object(
        uint64_t generation,
        uintptr_t object,
        uint32_t thread_id,
        PendingOperation* operation) noexcept;
    bool take_wait(
        uint64_t generation,
        uintptr_t wait_object,
        PendingOperation* operation) noexcept;
    void clear_object(uint64_t generation, uintptr_t object) noexcept;
    void clear_generation(uint64_t generation) noexcept;

    uint32_t depth() const noexcept;
    uint64_t dropped() const noexcept;

private:
    SRWLOCK lock_ = SRWLOCK_INIT;
    std::array<PendingOperation, kCapacity> entries_{};
    std::atomic<uint64_t> next_correlation_{1};
    std::atomic<uint32_t> depth_{0};
    std::atomic<uint64_t> dropped_{0};
};

} // namespace yddr::winapi
