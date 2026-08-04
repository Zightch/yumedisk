#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "yddr_winapi.h"

#include <windows.h>

#include <atomic>
#include <cstdint>

namespace yddr::winapi {

class EventRing;

class WriterBridge final {
public:
    WriterBridge() noexcept = default;
    ~WriterBridge();

    WriterBridge(const WriterBridge&) = delete;
    WriterBridge& operator=(const WriterBridge&) = delete;

    bool initialize(const YddrWinApiHost& host, EventRing* ring) noexcept;
    void notify() noexcept;
    bool drain(uint32_t timeout_ms) noexcept;
    bool shutdown(uint32_t timeout_ms) noexcept;

    uint64_t events_emitted() const noexcept;
    uint64_t dropped_host() const noexcept;

private:
    static DWORD WINAPI thread_entry(void* context) noexcept;
    DWORD run() noexcept;
    void drain_available() noexcept;
    void close_handles() noexcept;

    YddrWinApiHost host_{};
    EventRing* ring_ = nullptr;
    HANDLE wake_event_ = nullptr;
    HANDLE stop_event_ = nullptr;
    HANDLE drained_event_ = nullptr;
    HANDLE thread_ = nullptr;
    std::atomic<uint64_t> events_emitted_{0};
    std::atomic<uint64_t> dropped_host_{0};
    std::atomic<uint32_t> callbacks_in_flight_{0};
};

} // namespace yddr::winapi
