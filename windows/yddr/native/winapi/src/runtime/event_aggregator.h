#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "yddr_winapi.h"

#include <windows.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace yddr::winapi {

enum class AggregateDisposition {
    NotAggregated,
    Aggregated,
    Sampled,
};

enum class AggregateOutcome : uint32_t {
    Success = 0,
    Timeout = 1,
    Abandoned = 2,
    Alerted = 3,
    WouldBlock = 4,
    Pending = 5,
    Expected = 6,
};

struct AggregateSnapshot {
    uint16_t api = YDDR_WINAPI_API_NONE;
    uint16_t domain = YDDR_WINAPI_DOMAIN_UNKNOWN;
    AggregateOutcome outcome = AggregateOutcome::Success;
    uint64_t first_qpc = 0;
    uint64_t last_qpc = 0;
    uint64_t count = 0;
    uint64_t total_duration = 0;
    uint64_t maximum_duration = 0;
    uint64_t total_requested_bytes = 0;
    uint64_t total_completed_bytes = 0;
    uint32_t device_command = 0;
    bool has_device_command = false;
};

class EventAggregator final {
public:
    static constexpr size_t kApiCount = YDDR_WINAPI_API_CANCEL_IO + 1;
    static constexpr size_t kOutcomeCount = 7;
    static constexpr size_t kAggregationKeyCount = 9;
    static constexpr size_t kMaximumSnapshots =
        kApiCount * kOutcomeCount * kAggregationKeyCount;

    EventAggregator() = default;
    EventAggregator(const EventAggregator&) = delete;
    EventAggregator& operator=(const EventAggregator&) = delete;

    void reset() noexcept;
    AggregateDisposition observe(
        YddrWinApiEvent* event,
        uint64_t duration,
        bool preserve_detail) noexcept;
    size_t flush(
        AggregateSnapshot* snapshots,
        size_t capacity,
        bool wait_for_bucket) noexcept;

private:
    struct Bucket {
        SRWLOCK lock = SRWLOCK_INIT;
        std::atomic<uint64_t> seen{0};
        uint64_t count = 0;
        uint64_t total_duration = 0;
        uint64_t maximum_duration = 0;
        uint64_t total_requested_bytes = 0;
        uint64_t total_completed_bytes = 0;
        uint64_t first_qpc = 0;
        uint64_t last_qpc = 0;
        std::atomic<uint16_t> domain{YDDR_WINAPI_DOMAIN_UNKNOWN};
        std::atomic<uint64_t> contended_count{0};
        std::atomic<uint64_t> contended_total_duration{0};
        std::atomic<uint64_t> contended_maximum_duration{0};
        std::atomic<uint64_t> contended_requested_bytes{0};
        std::atomic<uint64_t> contended_completed_bytes{0};
    };

    std::array<Bucket, kMaximumSnapshots> buckets_{};
};

} // namespace yddr::winapi
