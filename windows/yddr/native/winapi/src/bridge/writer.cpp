#include "bridge/writer.h"

#include "ring/event_ring.h"
#include "runtime/hook_context.h"

namespace yddr::winapi {

WriterBridge::~WriterBridge() {
    if (thread_ != nullptr) {
        // The observer module is pinned after hooks are installed.  Destruction therefore only
        // happens during process teardown, where closing handles below a still-running writer
        // would be worse than waiting for its final host callback.
        (void)shutdown(INFINITE);
    }
    if (thread_ == nullptr) {
        close_handles();
    }
}

bool WriterBridge::initialize(const YddrWinApiHost& host, EventRing* ring) noexcept {
    if (thread_ != nullptr || host.record_event == nullptr || ring == nullptr) {
        return false;
    }
    host_ = host;
    ring_ = ring;
    wake_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    drained_event_ = CreateEventW(nullptr, TRUE, TRUE, nullptr);
    if (wake_event_ == nullptr || stop_event_ == nullptr || drained_event_ == nullptr) {
        close_handles();
        return false;
    }
    thread_ = CreateThread(nullptr, 0, &WriterBridge::thread_entry, this, 0, nullptr);
    if (thread_ == nullptr) {
        close_handles();
        return false;
    }
    return true;
}

void WriterBridge::notify() noexcept {
    if (drained_event_ != nullptr) {
        ResetEvent(drained_event_);
    }
    if (wake_event_ != nullptr) {
        SetEvent(wake_event_);
    }
}

bool WriterBridge::drain(uint32_t timeout_ms) noexcept {
    if (ring_ == nullptr || drained_event_ == nullptr) {
        return false;
    }
    if (ring_->depth() == 0 && callbacks_in_flight_.load(std::memory_order_acquire) == 0) {
        return true;
    }
    ResetEvent(drained_event_);
    if (ring_->depth() == 0 && callbacks_in_flight_.load(std::memory_order_acquire) == 0) {
        SetEvent(drained_event_);
        return true;
    }
    SetEvent(wake_event_);
    return WaitForSingleObject(drained_event_, timeout_ms) == WAIT_OBJECT_0;
}

bool WriterBridge::shutdown(uint32_t timeout_ms) noexcept {
    if (thread_ == nullptr) {
        return true;
    }
    SetEvent(stop_event_);
    SetEvent(wake_event_);
    if (WaitForSingleObject(thread_, timeout_ms) != WAIT_OBJECT_0) {
        return false;
    }
    CloseHandle(thread_);
    thread_ = nullptr;
    close_handles();
    return true;
}

uint64_t WriterBridge::events_emitted() const noexcept {
    return events_emitted_.load(std::memory_order_acquire);
}

uint64_t WriterBridge::dropped_host() const noexcept {
    return dropped_host_.load(std::memory_order_acquire);
}

DWORD WINAPI WriterBridge::thread_entry(void* context) noexcept {
    if (context == nullptr) {
        return ERROR_INVALID_PARAMETER;
    }
    return static_cast<WriterBridge*>(context)->run();
}

DWORD WriterBridge::run() noexcept {
    ScopedHookSuppression suppression;
    HANDLE waits[] = {stop_event_, wake_event_};
    for (;;) {
        const DWORD result = WaitForMultipleObjects(2, waits, FALSE, 100);
        drain_available();
        if (result == WAIT_OBJECT_0) {
            drain_available();
            return 0;
        }
        if (result == WAIT_FAILED) {
            return GetLastError();
        }
    }
}

void WriterBridge::drain_available() noexcept {
    if (ring_ == nullptr) {
        return;
    }
    YddrWinApiEvent event{};
    while (ring_->dequeue(&event)) {
        callbacks_in_flight_.fetch_add(1, std::memory_order_acq_rel);
        const uint32_t result = host_.record_event(host_.context, &event);
        if (result == YDDR_WINAPI_RESULT_OK) {
            events_emitted_.fetch_add(1, std::memory_order_relaxed);
        } else {
            dropped_host_.fetch_add(1, std::memory_order_relaxed);
        }
        callbacks_in_flight_.fetch_sub(1, std::memory_order_acq_rel);
    }
    if (ring_->depth() == 0 &&
        callbacks_in_flight_.load(std::memory_order_acquire) == 0 &&
        drained_event_ != nullptr) {
        SetEvent(drained_event_);
    }
}

void WriterBridge::close_handles() noexcept {
    if (wake_event_ != nullptr) {
        CloseHandle(wake_event_);
        wake_event_ = nullptr;
    }
    if (stop_event_ != nullptr) {
        CloseHandle(stop_event_);
        stop_event_ = nullptr;
    }
    if (drained_event_ != nullptr) {
        CloseHandle(drained_event_);
        drained_event_ = nullptr;
    }
}

} // namespace yddr::winapi
