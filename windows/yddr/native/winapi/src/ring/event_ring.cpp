#include "ring/event_ring.h"

#include <algorithm>
#include <limits>

namespace yddr::winapi {

EventRing::EventRing()
    : slots_(std::make_unique<Slot[]>(kCapacity)) {
    for (size_t index = 0; index < kCapacity; ++index) {
        slots_[index].sequence.store(index, std::memory_order_relaxed);
    }
}

bool EventRing::enqueue(const YddrWinApiEvent& event) noexcept {
    size_t position = enqueue_position_.load(std::memory_order_relaxed);
    for (;;) {
        Slot& slot = slots_[position % kCapacity];
        const size_t sequence = slot.sequence.load(std::memory_order_acquire);
        const intptr_t difference = static_cast<intptr_t>(sequence - position);
        if (difference == 0) {
            if (enqueue_position_.compare_exchange_weak(
                    position,
                    position + 1,
                    std::memory_order_relaxed,
                    std::memory_order_relaxed)) {
                slot.event = event;
                slot.sequence.store(position + 1, std::memory_order_release);
                return true;
            }
        } else if (difference < 0) {
            dropped_.fetch_add(1, std::memory_order_relaxed);
            return false;
        } else {
            position = enqueue_position_.load(std::memory_order_relaxed);
        }
    }
}

bool EventRing::dequeue(YddrWinApiEvent* event) noexcept {
    if (event == nullptr) {
        return false;
    }
    size_t position = dequeue_position_.load(std::memory_order_relaxed);
    for (;;) {
        Slot& slot = slots_[position % kCapacity];
        const size_t sequence = slot.sequence.load(std::memory_order_acquire);
        const intptr_t difference = static_cast<intptr_t>(sequence - (position + 1));
        if (difference == 0) {
            if (dequeue_position_.compare_exchange_weak(
                    position,
                    position + 1,
                    std::memory_order_relaxed,
                    std::memory_order_relaxed)) {
                *event = slot.event;
                slot.sequence.store(position + kCapacity, std::memory_order_release);
                return true;
            }
        } else if (difference < 0) {
            return false;
        } else {
            position = dequeue_position_.load(std::memory_order_relaxed);
        }
    }
}

uint32_t EventRing::depth() const noexcept {
    const size_t enqueued = enqueue_position_.load(std::memory_order_acquire);
    const size_t dequeued = dequeue_position_.load(std::memory_order_acquire);
    const size_t current = enqueued >= dequeued ? enqueued - dequeued : 0;
    return static_cast<uint32_t>(std::min(current, static_cast<size_t>(UINT32_MAX)));
}

uint64_t EventRing::dropped() const noexcept {
    return dropped_.load(std::memory_order_acquire);
}

} // namespace yddr::winapi
