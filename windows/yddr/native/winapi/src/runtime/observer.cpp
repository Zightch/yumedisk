#include "runtime/observer.h"

#include "runtime/hook_context.h"

#include <algorithm>
#include <limits>

namespace yddr::winapi {
namespace {

constexpr uint64_t kIncidentWindowSeconds = 5;
constexpr uint64_t kIncidentInitialDetailEvents = 1024;
constexpr uint64_t kIncidentDetailSampleInterval = 1024;
constexpr uint64_t kSlowStackMilliseconds = 250;
constexpr uint64_t kSlowIncidentMilliseconds = 2000;
constexpr uint64_t kAggregateFlushMilliseconds = 1000;
constexpr DWORD kScannerPeriodMilliseconds = 250;
constexpr int32_t kWsaWouldBlock = WSAEWOULDBLOCK;
constexpr int32_t kIoIncomplete = ERROR_IO_INCOMPLETE;

std::atomic<HMODULE> g_observer_module{nullptr};

bool compatible_abi(const YddrAbiVersion& abi) noexcept {
    return abi.struct_bytes == sizeof(YddrAbiVersion) && abi.major == YDDR_ABI_MAJOR &&
        abi.minor >= YDDR_ABI_MINOR;
}

bool benign_failure(const YddrWinApiEvent& event) noexcept {
    if ((event.flags &
            (YDDR_WINAPI_EVENT_FLAG_PENDING | YDDR_WINAPI_EVENT_FLAG_EXPECTED)) != 0) {
        return true;
    }
    return event.raw_error == kWsaWouldBlock || event.raw_error == kIoIncomplete;
}

bool is_expected_blocking_api(uint16_t api) noexcept {
    switch (api) {
    case YDDR_WINAPI_API_WSA_GET_OVERLAPPED_RESULT:
    case YDDR_WINAPI_API_GET_OVERLAPPED_RESULT:
    case YDDR_WINAPI_API_GET_QUEUED_COMPLETION_STATUS:
    case YDDR_WINAPI_API_GET_QUEUED_COMPLETION_STATUS_EX:
    case YDDR_WINAPI_API_SELECT:
    case YDDR_WINAPI_API_WAIT_FOR_SINGLE_OBJECT:
    case YDDR_WINAPI_API_WAIT_FOR_SINGLE_OBJECT_EX:
    case YDDR_WINAPI_API_WAIT_FOR_MULTIPLE_OBJECTS:
    case YDDR_WINAPI_API_WAIT_FOR_MULTIPLE_OBJECTS_EX:
    case YDDR_WINAPI_API_SLEEP:
    case YDDR_WINAPI_API_SLEEP_EX:
        return true;
    default:
        return false;
    }
}

uint64_t saturating_add(uint64_t left, uint64_t right) noexcept {
    return left > std::numeric_limits<uint64_t>::max() - right
        ? std::numeric_limits<uint64_t>::max()
        : left + right;
}

} // namespace

void set_observer_module(HMODULE module) noexcept {
    g_observer_module.store(module, std::memory_order_release);
}

Observer& Observer::instance() {
    static Observer observer;
    return observer;
}

Observer::Observer() {
    LARGE_INTEGER frequency{};
    if (QueryPerformanceFrequency(&frequency) != FALSE && frequency.QuadPart > 0) {
        qpc_frequency_ = static_cast<uint64_t>(frequency.QuadPart);
    }
}

uint32_t Observer::initialize(const YddrWinApiHost* host) noexcept {
    AcquireSRWLockExclusive(&lifecycle_lock_);
    if (state_.load(std::memory_order_acquire) != YDDR_WINAPI_STATE_UNINITIALIZED) {
        set_last_failure(YDDR_WINAPI_RESULT_INVALID_STATE, 0);
        ReleaseSRWLockExclusive(&lifecycle_lock_);
        return YDDR_WINAPI_RESULT_INVALID_STATE;
    }
    if (host == nullptr || host->struct_bytes != sizeof(YddrWinApiHost) ||
        !compatible_abi(host->abi) || host->record_event == nullptr) {
        const uint32_t result = host != nullptr && host->struct_bytes == sizeof(YddrWinApiHost) &&
                !compatible_abi(host->abi)
            ? YDDR_WINAPI_RESULT_ABI_MISMATCH
            : YDDR_WINAPI_RESULT_INVALID_ARGUMENT;
        set_last_failure(result, 0);
        ReleaseSRWLockExclusive(&lifecycle_lock_);
        return result;
    }

    if (!real_.resolve()) {
        const DWORD error = GetLastError();
        state_.store(YDDR_WINAPI_STATE_FAILED, std::memory_order_release);
        set_last_failure(YDDR_WINAPI_RESULT_SYSTEM_ERROR, error);
        ReleaseSRWLockExclusive(&lifecycle_lock_);
        return YDDR_WINAPI_RESULT_SYSTEM_ERROR;
    }

    hooks_drained_ = CreateEventW(nullptr, TRUE, TRUE, nullptr);
    scanner_stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (hooks_drained_ == nullptr || scanner_stop_ == nullptr ||
        !writer_.initialize(*host, &ring_) ||
        !hooks_.initialize(g_observer_module.load(std::memory_order_acquire), &real_)) {
        const DWORD error = GetLastError();
        cleanup_failed_initialization();
        state_.store(YDDR_WINAPI_STATE_FAILED, std::memory_order_release);
        set_last_failure(YDDR_WINAPI_RESULT_SYSTEM_ERROR, error);
        ReleaseSRWLockExclusive(&lifecycle_lock_);
        return YDDR_WINAPI_RESULT_SYSTEM_ERROR;
    }

    hooks_.scan();
    if (hooks_.hook_count() == 0) {
        cleanup_failed_initialization();
        state_.store(YDDR_WINAPI_STATE_FAILED, std::memory_order_release);
        set_last_failure(YDDR_WINAPI_RESULT_NO_HOOKS, 0);
        ReleaseSRWLockExclusive(&lifecycle_lock_);
        return YDDR_WINAPI_RESULT_NO_HOOKS;
    }
    if (!pin_module()) {
        const DWORD error = GetLastError();
        cleanup_failed_initialization();
        state_.store(YDDR_WINAPI_STATE_FAILED, std::memory_order_release);
        set_last_failure(YDDR_WINAPI_RESULT_SYSTEM_ERROR, error);
        ReleaseSRWLockExclusive(&lifecycle_lock_);
        return YDDR_WINAPI_RESULT_SYSTEM_ERROR;
    }

    scanner_thread_ = CreateThread(nullptr, 0, &Observer::scanner_entry, this, 0, nullptr);
    if (scanner_thread_ == nullptr) {
        const DWORD error = GetLastError();
        cleanup_failed_initialization();
        state_.store(YDDR_WINAPI_STATE_FAILED, std::memory_order_release);
        set_last_failure(YDDR_WINAPI_RESULT_SYSTEM_ERROR, error);
        ReleaseSRWLockExclusive(&lifecycle_lock_);
        return YDDR_WINAPI_RESULT_SYSTEM_ERROR;
    }

    shutdown_requested_.store(false, std::memory_order_release);
    state_.store(YDDR_WINAPI_STATE_INITIALIZED, std::memory_order_release);
    set_last_failure(YDDR_WINAPI_RESULT_OK, 0);
    ReleaseSRWLockExclusive(&lifecycle_lock_);
    return YDDR_WINAPI_RESULT_OK;
}

uint32_t Observer::start_session(const YddrWinApiSessionConfig* config) noexcept {
    AcquireSRWLockExclusive(&lifecycle_lock_);
    if (state_.load(std::memory_order_acquire) != YDDR_WINAPI_STATE_INITIALIZED ||
        shutdown_requested_.load(std::memory_order_acquire)) {
        set_last_failure(YDDR_WINAPI_RESULT_INVALID_STATE, 0);
        ReleaseSRWLockExclusive(&lifecycle_lock_);
        return YDDR_WINAPI_RESULT_INVALID_STATE;
    }
    if (config == nullptr || config->struct_bytes != sizeof(YddrWinApiSessionConfig) ||
        config->reserved != 0 || config->session_generation == 0 ||
        (config->session_id_high == 0 && config->session_id_low == 0)) {
        set_last_failure(YDDR_WINAPI_RESULT_INVALID_ARGUMENT, 0);
        ReleaseSRWLockExclusive(&lifecycle_lock_);
        return YDDR_WINAPI_RESULT_INVALID_ARGUMENT;
    }
    // Hooks may legitimately span diagnostic session boundaries (for example a blocking
    // socket read). Their events carry the generation captured on entry and are discarded
    // when they eventually return if that generation is no longer active.
    if (ring_.depth() != 0) {
        set_last_failure(YDDR_WINAPI_RESULT_INVALID_STATE, 0);
        ReleaseSRWLockExclusive(&lifecycle_lock_);
        return YDDR_WINAPI_RESULT_INVALID_STATE;
    }

    aggregator_.reset();
    generation_.store(config->session_generation, std::memory_order_release);
    event_sequence_.store(1, std::memory_order_release);
    incident_id_.store(0, std::memory_order_release);
    incident_until_qpc_.store(0, std::memory_order_release);
    incident_event_sequence_.store(0, std::memory_order_release);
    recording_.store(true, std::memory_order_release);
    state_.store(YDDR_WINAPI_STATE_RUNNING, std::memory_order_release);
    set_last_failure(YDDR_WINAPI_RESULT_OK, 0);

    hooks_.begin_session(config->session_generation);

    const uint64_t now = qpc_now();
    YddrWinApiEvent event = make_event(
        YDDR_WINAPI_EVENT_RUNTIME,
        YDDR_WINAPI_API_NONE,
        now,
        now);
    event.auxiliary = qpc_frequency_;
    submit(event, false);
    ReleaseSRWLockExclusive(&lifecycle_lock_);
    return YDDR_WINAPI_RESULT_OK;
}

uint32_t Observer::activate_incident(
    const YddrWinApiIncidentActivation* activation) noexcept {
    if (activation == nullptr || activation->struct_bytes != sizeof(*activation) ||
        activation->reserved != 0 || activation->session_generation == 0 ||
        activation->incident_id == 0 || activation->until_qpc == 0) {
        return YDDR_WINAPI_RESULT_INVALID_ARGUMENT;
    }
    if (state_.load(std::memory_order_acquire) != YDDR_WINAPI_STATE_RUNNING ||
        !recording_.load(std::memory_order_acquire) ||
        generation_.load(std::memory_order_acquire) != activation->session_generation) {
        return YDDR_WINAPI_RESULT_INVALID_STATE;
    }
    incident_id_.store(activation->incident_id, std::memory_order_release);
    incident_event_sequence_.store(0, std::memory_order_release);
    incident_until_qpc_.store(activation->until_qpc, std::memory_order_release);
    return YDDR_WINAPI_RESULT_OK;
}

uint32_t Observer::stop_session(uint32_t timeout_ms) noexcept {
    AcquireSRWLockExclusive(&lifecycle_lock_);
    if (shutdown_requested_.load(std::memory_order_acquire)) {
        set_last_failure(YDDR_WINAPI_RESULT_INVALID_STATE, 0);
        ReleaseSRWLockExclusive(&lifecycle_lock_);
        return YDDR_WINAPI_RESULT_INVALID_STATE;
    }
    const uint32_t result = stop_locked(timeout_ms, false);
    ReleaseSRWLockExclusive(&lifecycle_lock_);
    return result;
}

uint32_t Observer::shutdown(uint32_t timeout_ms) noexcept {
    AcquireSRWLockExclusive(&lifecycle_lock_);
    uint32_t current = state_.load(std::memory_order_acquire);
    if (current == YDDR_WINAPI_STATE_SHUTDOWN) {
        set_last_failure(YDDR_WINAPI_RESULT_OK, 0);
        ReleaseSRWLockExclusive(&lifecycle_lock_);
        return YDDR_WINAPI_RESULT_OK;
    }
    if (current == YDDR_WINAPI_STATE_UNINITIALIZED) {
        set_last_failure(YDDR_WINAPI_RESULT_INVALID_STATE, 0);
        ReleaseSRWLockExclusive(&lifecycle_lock_);
        return YDDR_WINAPI_RESULT_INVALID_STATE;
    }

    shutdown_requested_.store(true, std::memory_order_release);
    const uint64_t started_ms = GetTickCount64();
    if (current == YDDR_WINAPI_STATE_RUNNING || current == YDDR_WINAPI_STATE_STOPPING) {
        const uint32_t result = stop_locked(timeout_ms, true);
        if (result != YDDR_WINAPI_RESULT_OK) {
            ReleaseSRWLockExclusive(&lifecycle_lock_);
            return result;
        }
    }

    state_.store(YDDR_WINAPI_STATE_STOPPING, std::memory_order_release);
    if (scanner_stop_ != nullptr) {
        SetEvent(scanner_stop_);
    }
    if (scanner_thread_ != nullptr) {
        const uint32_t remaining = remaining_timeout(started_ms, timeout_ms);
        if (WaitForSingleObject(scanner_thread_, remaining) != WAIT_OBJECT_0) {
            set_last_failure(YDDR_WINAPI_RESULT_TIMEOUT, 0);
            ReleaseSRWLockExclusive(&lifecycle_lock_);
            return YDDR_WINAPI_RESULT_TIMEOUT;
        }
        CloseHandle(scanner_thread_);
        scanner_thread_ = nullptr;
    }
    if (!writer_.shutdown(remaining_timeout(started_ms, timeout_ms))) {
        set_last_failure(YDDR_WINAPI_RESULT_TIMEOUT, 0);
        ReleaseSRWLockExclusive(&lifecycle_lock_);
        return YDDR_WINAPI_RESULT_TIMEOUT;
    }

    if (scanner_stop_ != nullptr) {
        CloseHandle(scanner_stop_);
        scanner_stop_ = nullptr;
    }
    if (hooks_drained_ != nullptr) {
        CloseHandle(hooks_drained_);
        hooks_drained_ = nullptr;
    }
    state_.store(YDDR_WINAPI_STATE_SHUTDOWN, std::memory_order_release);
    set_last_failure(YDDR_WINAPI_RESULT_OK, 0);
    ReleaseSRWLockExclusive(&lifecycle_lock_);
    return YDDR_WINAPI_RESULT_OK;
}

uint32_t Observer::query_status(YddrWinApiStatus* status) const noexcept {
    if (status == nullptr || status->struct_bytes != sizeof(YddrWinApiStatus) ||
        !compatible_abi(status->abi)) {
        return status != nullptr && status->struct_bytes == sizeof(YddrWinApiStatus) &&
                !compatible_abi(status->abi)
            ? YDDR_WINAPI_RESULT_ABI_MISMATCH
            : YDDR_WINAPI_RESULT_INVALID_ARGUMENT;
    }
    YddrWinApiStatus snapshot{};
    snapshot.struct_bytes = sizeof(snapshot);
    snapshot.abi = {sizeof(YddrAbiVersion), YDDR_ABI_MAJOR, YDDR_ABI_MINOR};
    snapshot.state = state_.load(std::memory_order_acquire);
    snapshot.last_result = last_result_.load(std::memory_order_acquire);
    snapshot.system_error = system_error_.load(std::memory_order_acquire);
    snapshot.session_generation = generation_.load(std::memory_order_acquire);
    snapshot.events_emitted = writer_.events_emitted();
    snapshot.dropped_ring = ring_.dropped();
    snapshot.dropped_host = writer_.dropped_host();
    snapshot.dropped_pending = pending_.dropped();
    snapshot.hook_count = hooks_.hook_count();
    snapshot.module_count = hooks_.module_count();
    snapshot.ring_capacity = static_cast<uint32_t>(EventRing::kCapacity);
    snapshot.ring_depth = ring_.depth();
    snapshot.pending_depth = pending_.depth();
    snapshot.in_flight_hooks = in_flight_hooks_.load(std::memory_order_acquire);
    snapshot.dropped_coverage = hooks_.dropped_coverage();
    snapshot.coverage_total = hooks_.coverage_total();
    snapshot.coverage_hooked = hooks_.coverage_hooked();
    snapshot.coverage_excluded = hooks_.coverage_excluded();
    snapshot.coverage_unknown = hooks_.coverage_unknown();
    snapshot.coverage_dynamic = hooks_.coverage_dynamic();
    snapshot.coverage_capacity = static_cast<uint32_t>(CoverageRegistry::kCapacity);
    snapshot.active_incident_id = incident_id_.load(std::memory_order_acquire);
    snapshot.incident_until_qpc = incident_until_qpc_.load(std::memory_order_acquire);
    *status = snapshot;
    return YDDR_WINAPI_RESULT_OK;
}

uint32_t Observer::query_coverage(YddrWinApiCoverageQuery* query) const noexcept {
    return hooks_.query_coverage(query);
}

bool Observer::try_enter_hook() noexcept {
    if (hook_thread_inside() || hook_thread_suppressed() ||
        !recording_.load(std::memory_order_acquire)) {
        return false;
    }
    set_hook_thread_inside(true);
    in_flight_hooks_.fetch_add(1, std::memory_order_acq_rel);
    if (recording_.load(std::memory_order_acquire)) {
        return true;
    }
    set_hook_thread_inside(false);
    if (in_flight_hooks_.fetch_sub(1, std::memory_order_acq_rel) == 1 &&
        hooks_drained_ != nullptr) {
        SetEvent(hooks_drained_);
    }
    return false;
}

void Observer::leave_hook(DWORD last_error, int wsa_error) noexcept {
    set_hook_thread_inside(false);
    if (in_flight_hooks_.fetch_sub(1, std::memory_order_acq_rel) == 1 &&
        hooks_drained_ != nullptr) {
        SetEvent(hooks_drained_);
    }
    restore_errors(last_error, wsa_error);
}

void Observer::restore_errors(DWORD last_error, int wsa_error) noexcept {
    if (real_.wsa_set_last_error != nullptr) {
        real_.wsa_set_last_error(wsa_error);
    } else {
        WSASetLastError(wsa_error);
    }
    if (real_.set_last_error != nullptr) {
        real_.set_last_error(last_error);
    } else {
        SetLastError(last_error);
    }
}

RealApis& Observer::real() noexcept {
    return real_;
}

PendingTable& Observer::pending() noexcept {
    return pending_;
}

HookRegistry& Observer::hooks() noexcept {
    return hooks_;
}

uint64_t Observer::generation() const noexcept {
    return generation_.load(std::memory_order_acquire);
}

uint64_t Observer::qpc_now() const noexcept {
    LARGE_INTEGER counter{};
    return QueryPerformanceCounter(&counter) != FALSE && counter.QuadPart >= 0
        ? static_cast<uint64_t>(counter.QuadPart)
        : 0;
}

uint64_t Observer::qpc_frequency() const noexcept {
    return qpc_frequency_;
}

YddrWinApiEvent Observer::make_event(
    uint16_t kind,
    uint16_t api,
    uint64_t begin,
    uint64_t end) noexcept {
    YddrWinApiEvent event{};
    event.struct_bytes = sizeof(event);
    event.schema_major = YDDR_WINAPI_EVENT_SCHEMA_MAJOR;
    event.schema_minor = YDDR_WINAPI_EVENT_SCHEMA_MINOR;
    event.event_kind = kind;
    event.api = api;
    event.domain = hooks_.domain_for_api(api);
    event.session_generation = generation();
    event.qpc_begin = begin;
    event.qpc_end = end;
    event.process_id = GetCurrentProcessId();
    event.thread_id = GetCurrentThreadId();
    return event;
}

void Observer::submit(YddrWinApiEvent event, bool capture) noexcept {
    if (!recording_.load(std::memory_order_acquire) ||
        event.session_generation != generation_.load(std::memory_order_acquire)) {
        return;
    }
    const uint64_t duration = event.qpc_end >= event.qpc_begin
        ? event.qpc_end - event.qpc_begin
        : 0;
    const bool slow_stack = duration >= (qpc_frequency_ * kSlowStackMilliseconds) / 1000;
    const bool slow_incident =
        duration >= (qpc_frequency_ * kSlowIncidentMilliseconds) / 1000 &&
        !is_expected_blocking_api(event.api) &&
        (event.flags & YDDR_WINAPI_EVENT_FLAG_EXPECTED) == 0;
    const bool meaningful_failure =
        (event.flags & YDDR_WINAPI_EVENT_FLAG_FAILED) != 0 && !benign_failure(event);
    if (meaningful_failure || slow_incident) {
        begin_incident(&event);
    } else {
        const uint64_t until = incident_until_qpc_.load(std::memory_order_acquire);
        if (event.qpc_end < until) {
            event.incident_id = incident_id_.load(std::memory_order_acquire);
            event.flags |= YDDR_WINAPI_EVENT_FLAG_INCIDENT_ACTIVE;
        }
    }
    bool incident_detail = false;
    if (event.incident_id != 0) {
        const uint64_t incident_index =
            incident_event_sequence_.fetch_add(1, std::memory_order_relaxed) + 1;
        incident_detail =
            (event.flags & YDDR_WINAPI_EVENT_FLAG_INCIDENT_START) != 0 ||
            incident_index <= kIncidentInitialDetailEvents ||
            incident_index % kIncidentDetailSampleInterval == 0;
        if (!incident_detail && !capture && !meaningful_failure && !slow_stack) {
            event.incident_id = 0;
            event.flags &= ~YDDR_WINAPI_EVENT_FLAG_INCIDENT_ACTIVE;
        }
    }
    const bool preserve_detail =
        capture || meaningful_failure || slow_stack || incident_detail;
    if (preserve_detail) {
        capture_stack(&event);
    }
    const AggregateDisposition disposition =
        aggregator_.observe(&event, duration, preserve_detail);
    if (disposition == AggregateDisposition::Aggregated) {
        return;
    }
    enqueue_event(event);
}

void Observer::enqueue_event(YddrWinApiEvent event) noexcept {
    if (event.session_generation != generation_.load(std::memory_order_acquire)) {
        return;
    }
    event.sequence = event_sequence_.fetch_add(1, std::memory_order_relaxed);
    if (ring_.enqueue(event)) {
        writer_.notify();
    }
}

void Observer::flush_aggregates(bool wait_for_bucket) noexcept {
    std::array<AggregateSnapshot, EventAggregator::kMaximumSnapshots> snapshots{};
    const size_t count =
        aggregator_.flush(snapshots.data(), snapshots.size(), wait_for_bucket);
    for (size_t index = 0; index < count; ++index) {
        const AggregateSnapshot& snapshot = snapshots[index];
        YddrWinApiEvent event = make_event(
            YDDR_WINAPI_EVENT_RUNTIME,
            snapshot.api,
            snapshot.first_qpc,
            snapshot.last_qpc);
        event.domain = snapshot.domain;
        event.flags = YDDR_WINAPI_EVENT_FLAG_AGGREGATE;
        event.thread_id = 0;
        event.object = snapshot.count;
        event.auxiliary = snapshot.total_duration;
        event.return_value = snapshot.maximum_duration >
                static_cast<uint64_t>(std::numeric_limits<int64_t>::max())
            ? std::numeric_limits<int64_t>::max()
            : static_cast<int64_t>(snapshot.maximum_duration);
        event.requested_bytes = snapshot.total_requested_bytes >
                std::numeric_limits<uint32_t>::max()
            ? std::numeric_limits<uint32_t>::max()
            : static_cast<uint32_t>(snapshot.total_requested_bytes);
        event.completed_bytes = snapshot.total_completed_bytes >
                std::numeric_limits<uint32_t>::max()
            ? std::numeric_limits<uint32_t>::max()
            : static_cast<uint32_t>(snapshot.total_completed_bytes);
        event.control_code = static_cast<uint32_t>(snapshot.outcome);
        if (snapshot.has_device_command) {
            event.flags |= YDDR_WINAPI_EVENT_FLAG_DEVICE_COMMAND;
            event.device_command = snapshot.device_command;
        }
        enqueue_event(event);
    }
}

void Observer::record_module(HMODULE module, uint64_t image_size) noexcept {
    if (!recording_.load(std::memory_order_acquire) || module == nullptr) {
        return;
    }
    const uint64_t now = qpc_now();
    YddrWinApiEvent event = make_event(
        YDDR_WINAPI_EVENT_MODULE_LOAD,
        YDDR_WINAPI_API_NONE,
        now,
        now);
    event.object = reinterpret_cast<uint64_t>(module);
    event.auxiliary = image_size;
    submit(event, false);
}

void Observer::record_module_unload(HMODULE module) noexcept {
    if (!recording_.load(std::memory_order_acquire) || module == nullptr) {
        return;
    }
    const uint64_t now = qpc_now();
    YddrWinApiEvent event = make_event(
        YDDR_WINAPI_EVENT_MODULE_UNLOAD,
        YDDR_WINAPI_API_NONE,
        now,
        now);
    event.object = reinterpret_cast<uint64_t>(module);
    submit(event, false);
    hooks_.module_unloaded(module);
}

DWORD WINAPI Observer::scanner_entry(void* context) noexcept {
    if (context == nullptr) {
        return ERROR_INVALID_PARAMETER;
    }
    return static_cast<Observer*>(context)->run_scanner();
}

DWORD Observer::run_scanner() noexcept {
    ScopedHookSuppression suppression;
    uint64_t next_aggregate_flush = 0;
    for (;;) {
        hooks_.scan();
        if (recording_.load(std::memory_order_acquire)) {
            const uint64_t now = qpc_now();
            if (next_aggregate_flush == 0 || now >= next_aggregate_flush) {
                flush_aggregates(false);
                next_aggregate_flush = saturating_add(
                    now,
                    (qpc_frequency_ * kAggregateFlushMilliseconds) / 1000);
            }
        } else {
            next_aggregate_flush = 0;
        }
        const DWORD result = WaitForSingleObject(scanner_stop_, kScannerPeriodMilliseconds);
        if (result == WAIT_OBJECT_0) {
            return ERROR_SUCCESS;
        }
        if (result == WAIT_FAILED) {
            return GetLastError();
        }
    }
}

void Observer::capture_stack(YddrWinApiEvent* event) noexcept {
    static_assert(sizeof(uintptr_t) == sizeof(uint64_t), "yddr-winapi requires x64");
    if (event == nullptr || real_.capture_stack == nullptr) {
        return;
    }
    ULONG hash = 0;
    const USHORT count = real_.capture_stack(
        2,
        YDDR_WINAPI_STACK_CAPACITY,
        reinterpret_cast<PVOID*>(event->stack),
        &hash);
    event->stack_count = std::min<uint32_t>(count, YDDR_WINAPI_STACK_CAPACITY);
    if (event->stack_count != 0) {
        event->flags |= YDDR_WINAPI_EVENT_FLAG_STACK;
    }
}

void Observer::begin_incident(YddrWinApiEvent* event) noexcept {
    if (event == nullptr) {
        return;
    }
    const uint64_t now = event->qpc_end;
    uint64_t until = incident_until_qpc_.load(std::memory_order_acquire);
    if (now >= until && !incident_lock_.test_and_set(std::memory_order_acquire)) {
        until = incident_until_qpc_.load(std::memory_order_relaxed);
        if (now >= until) {
            uint64_t id = incident_sequence_.fetch_add(1, std::memory_order_relaxed);
            if (id == 0) {
                id = incident_sequence_.fetch_add(1, std::memory_order_relaxed);
            }
            incident_id_.store(id, std::memory_order_release);
            incident_event_sequence_.store(0, std::memory_order_release);
            incident_until_qpc_.store(
                saturating_add(now, qpc_frequency_ * kIncidentWindowSeconds),
                std::memory_order_release);
            event->flags |= YDDR_WINAPI_EVENT_FLAG_INCIDENT_START;
        }
        incident_lock_.clear(std::memory_order_release);
    }
    event->incident_id = incident_id_.load(std::memory_order_acquire);
    if (event->incident_id != 0 &&
        now < incident_until_qpc_.load(std::memory_order_acquire)) {
        event->flags |= YDDR_WINAPI_EVENT_FLAG_INCIDENT_ACTIVE;
    }
}

void Observer::set_last_failure(uint32_t result, uint32_t system_error) noexcept {
    last_result_.store(result, std::memory_order_release);
    system_error_.store(system_error, std::memory_order_release);
}

uint32_t Observer::stop_locked(uint32_t timeout_ms, bool for_shutdown) noexcept {
    const uint32_t current = state_.load(std::memory_order_acquire);
    if (current == YDDR_WINAPI_STATE_RUNNING) {
        state_.store(YDDR_WINAPI_STATE_STOPPING, std::memory_order_release);
        recording_.store(false, std::memory_order_release);
    } else if (current != YDDR_WINAPI_STATE_STOPPING) {
        set_last_failure(YDDR_WINAPI_RESULT_INVALID_STATE, 0);
        return YDDR_WINAPI_RESULT_INVALID_STATE;
    }

    const uint64_t started_ms = GetTickCount64();
    // A regular session stop must not wait for every hooked call to return: blocking WinAPI
    // calls can remain in flight for the lifetime of the process. Shutdown still waits before
    // tearing down the observer runtime; session stop only closes admission and drains events
    // that were already submitted to the native ring.
    if (for_shutdown && !wait_for_hooks(timeout_ms)) {
        set_last_failure(YDDR_WINAPI_RESULT_TIMEOUT, 0);
        return YDDR_WINAPI_RESULT_TIMEOUT;
    }
    hooks_.end_session(generation());
    pending_.clear_generation(generation());
    if (!writer_.drain(remaining_timeout(started_ms, timeout_ms))) {
        set_last_failure(YDDR_WINAPI_RESULT_TIMEOUT, 0);
        return YDDR_WINAPI_RESULT_TIMEOUT;
    }
    flush_aggregates(true);
    if (!writer_.drain(remaining_timeout(started_ms, timeout_ms))) {
        set_last_failure(YDDR_WINAPI_RESULT_TIMEOUT, 0);
        return YDDR_WINAPI_RESULT_TIMEOUT;
    }
    incident_id_.store(0, std::memory_order_release);
    incident_until_qpc_.store(0, std::memory_order_release);
    incident_event_sequence_.store(0, std::memory_order_release);
    if (!for_shutdown) {
        state_.store(YDDR_WINAPI_STATE_INITIALIZED, std::memory_order_release);
    }
    set_last_failure(YDDR_WINAPI_RESULT_OK, 0);
    return YDDR_WINAPI_RESULT_OK;
}

bool Observer::pin_module() noexcept {
    HMODULE pinned = nullptr;
    return GetModuleHandleExW(
               GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
               reinterpret_cast<LPCWSTR>(&g_observer_module),
               &pinned) != FALSE;
}

void Observer::cleanup_failed_initialization() noexcept {
    recording_.store(false, std::memory_order_release);
    if (scanner_stop_ != nullptr) {
        SetEvent(scanner_stop_);
    }
    if (scanner_thread_ != nullptr) {
        WaitForSingleObject(scanner_thread_, INFINITE);
        CloseHandle(scanner_thread_);
        scanner_thread_ = nullptr;
    }
    (void)writer_.shutdown(INFINITE);
    if (scanner_stop_ != nullptr) {
        CloseHandle(scanner_stop_);
        scanner_stop_ = nullptr;
    }
    if (hooks_drained_ != nullptr) {
        CloseHandle(hooks_drained_);
        hooks_drained_ = nullptr;
    }
}

bool Observer::wait_for_hooks(uint32_t timeout_ms) noexcept {
    if (in_flight_hooks_.load(std::memory_order_acquire) == 0) {
        return true;
    }
    if (hooks_drained_ == nullptr) {
        return false;
    }
    ResetEvent(hooks_drained_);
    if (in_flight_hooks_.load(std::memory_order_acquire) == 0) {
        SetEvent(hooks_drained_);
        return true;
    }
    return WaitForSingleObject(hooks_drained_, timeout_ms) == WAIT_OBJECT_0;
}

uint32_t Observer::remaining_timeout(uint64_t started_ms, uint32_t timeout_ms) const noexcept {
    if (timeout_ms == INFINITE) {
        return INFINITE;
    }
    const uint64_t now = GetTickCount64();
    const uint64_t elapsed = now >= started_ms ? now - started_ms : 0;
    return elapsed >= timeout_ms ? 0 : timeout_ms - static_cast<uint32_t>(elapsed);
}

} // namespace yddr::winapi
