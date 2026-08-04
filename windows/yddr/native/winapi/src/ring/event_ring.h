#pragma once

#include "yddr_winapi.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace yddr::winapi {

class EventRing final {
public:
    static constexpr size_t kCapacity = 16384;

    EventRing();

    EventRing(const EventRing&) = delete;
    EventRing& operator=(const EventRing&) = delete;

    bool enqueue(const YddrWinApiEvent& event) noexcept;
    bool dequeue(YddrWinApiEvent* event) noexcept;

    uint32_t depth() const noexcept;
    uint64_t dropped() const noexcept;

private:
    struct Slot {
        std::atomic<size_t> sequence{0};
        YddrWinApiEvent event{};
    };

    std::unique_ptr<Slot[]> slots_;
    std::atomic<size_t> enqueue_position_{0};
    std::atomic<size_t> dequeue_position_{0};
    std::atomic<uint64_t> dropped_{0};
};

} // namespace yddr::winapi
