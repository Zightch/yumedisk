#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "bridge/writer.h"
#include "correlation/pending_table.h"
#include "hook/registry.h"
#include "ring/event_ring.h"
#include "runtime/event_aggregator.h"
#include "runtime/real_apis.h"
#include "yddr_winapi.h"

#include <windows.h>

#include <atomic>
#include <cstdint>

namespace yddr::winapi {

void set_observer_module(HMODULE module) noexcept;

class Observer final {
public:
    static Observer& instance();

    Observer(const Observer&) = delete;
    Observer& operator=(const Observer&) = delete;

    uint32_t initialize(const YddrWinApiHost* host) noexcept;
    uint32_t start_session(const YddrWinApiSessionConfig* config) noexcept;
    uint32_t activate_incident(const YddrWinApiIncidentActivation* activation) noexcept;
    uint32_t stop_session(uint32_t timeout_ms) noexcept;
    uint32_t shutdown(uint32_t timeout_ms) noexcept;
    uint32_t query_status(YddrWinApiStatus* status) const noexcept;
    uint32_t query_coverage(YddrWinApiCoverageQuery* query) const noexcept;

    bool try_enter_hook() noexcept;
    void leave_hook(DWORD last_error, int wsa_error) noexcept;
    void restore_errors(DWORD last_error, int wsa_error) noexcept;

    RealApis& real() noexcept;
    PendingTable& pending() noexcept;
    HookRegistry& hooks() noexcept;

    uint64_t generation() const noexcept;
    uint64_t qpc_now() const noexcept;
    uint64_t qpc_frequency() const noexcept;

    YddrWinApiEvent make_event(
        uint16_t kind,
        uint16_t api,
        uint64_t begin,
        uint64_t end) noexcept;
    void submit(YddrWinApiEvent event, bool capture_stack) noexcept;
    void record_module(HMODULE module, uint64_t image_size) noexcept;
    void record_module_unload(HMODULE module) noexcept;

private:
    Observer();

    static DWORD WINAPI scanner_entry(void* context) noexcept;
    DWORD run_scanner() noexcept;

    void capture_stack(YddrWinApiEvent* event) noexcept;
    void begin_incident(YddrWinApiEvent* event) noexcept;
    void enqueue_event(YddrWinApiEvent event) noexcept;
    void flush_aggregates(bool wait_for_bucket) noexcept;
    void set_last_failure(uint32_t result, uint32_t system_error) noexcept;
    uint32_t stop_locked(uint32_t timeout_ms, bool for_shutdown) noexcept;
    bool pin_module() noexcept;
    void cleanup_failed_initialization() noexcept;
    bool wait_for_hooks(uint32_t timeout_ms) noexcept;
    uint32_t remaining_timeout(uint64_t started_ms, uint32_t timeout_ms) const noexcept;

    mutable SRWLOCK lifecycle_lock_ = SRWLOCK_INIT;
    EventRing ring_;
    PendingTable pending_;
    RealApis real_;
    HookRegistry hooks_;
    EventAggregator aggregator_;
    WriterBridge writer_;
    HANDLE scanner_stop_ = nullptr;
    HANDLE scanner_thread_ = nullptr;
    HANDLE hooks_drained_ = nullptr;
    std::atomic<uint32_t> state_{YDDR_WINAPI_STATE_UNINITIALIZED};
    std::atomic<bool> recording_{false};
    std::atomic<uint64_t> generation_{0};
    std::atomic<uint64_t> event_sequence_{1};
    std::atomic<uint64_t> incident_sequence_{1};
    std::atomic<uint64_t> incident_id_{0};
    std::atomic<uint64_t> incident_until_qpc_{0};
    std::atomic<uint64_t> incident_event_sequence_{0};
    std::atomic_flag incident_lock_ = ATOMIC_FLAG_INIT;
    std::atomic<uint32_t> in_flight_hooks_{0};
    std::atomic<bool> shutdown_requested_{false};
    std::atomic<uint32_t> last_result_{YDDR_WINAPI_RESULT_OK};
    std::atomic<uint32_t> system_error_{0};
    uint64_t qpc_frequency_ = 1;
};

} // namespace yddr::winapi
