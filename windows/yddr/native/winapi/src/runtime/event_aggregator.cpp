#include "runtime/event_aggregator.h"

#include <algorithm>
#include <limits>

namespace yddr::winapi {
namespace {

constexpr uint64_t kDetailSampleInterval = 1024;
constexpr uint32_t kAlwaysForbiddenFlags =
    YDDR_WINAPI_EVENT_FLAG_STACK |
    YDDR_WINAPI_EVENT_FLAG_INCIDENT_START |
    YDDR_WINAPI_EVENT_FLAG_INCIDENT_ACTIVE;
constexpr uint32_t kStandardForbiddenFlags =
    YDDR_WINAPI_EVENT_FLAG_FAILED |
    YDDR_WINAPI_EVENT_FLAG_PENDING |
    YDDR_WINAPI_EVENT_FLAG_COMPLETION |
    YDDR_WINAPI_EVENT_FLAG_NATIVE_STATUS |
    YDDR_WINAPI_EVENT_FLAG_EXPECTED;
constexpr int32_t kWsaWouldBlock = WSAEWOULDBLOCK;
constexpr int32_t kIoIncomplete = ERROR_IO_INCOMPLETE;
constexpr uint32_t kAfdPollControlCode = 0x00012024;
constexpr uint32_t kYumeDiskAppCommandControlCode = 0x00222402;
constexpr size_t kInvalidAggregationKey = EventAggregator::kAggregationKeyCount;
constexpr std::array<uint32_t, EventAggregator::kAggregationKeyCount> kDeviceCommands{
    0,
    20,
    21,
    22,
    23,
    24,
    25,
    27,
    28,
};

uint64_t saturating_add(uint64_t left, uint64_t right) noexcept {
    return left > std::numeric_limits<uint64_t>::max() - right
        ? std::numeric_limits<uint64_t>::max()
        : left + right;
}

bool expected_blocking_api(uint16_t api) noexcept {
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

bool readiness_event(const YddrWinApiEvent& event) noexcept {
    switch (event.api) {
    case YDDR_WINAPI_API_RECV:
    case YDDR_WINAPI_API_SEND:
        return event.return_value > 0 || event.raw_error == kWsaWouldBlock;
    case YDDR_WINAPI_API_WSA_GET_LAST_ERROR:
    case YDDR_WINAPI_API_GET_LAST_ERROR:
        return event.raw_error == ERROR_SUCCESS || event.raw_error == kWsaWouldBlock ||
            event.raw_error == kIoIncomplete ||
            (event.flags & YDDR_WINAPI_EVENT_FLAG_PENDING) != 0;
    case YDDR_WINAPI_API_RTL_NT_STATUS_TO_DOS_ERROR:
        return (event.flags & YDDR_WINAPI_EVENT_FLAG_PENDING) != 0;
    case YDDR_WINAPI_API_NT_DEVICE_IO_CONTROL_FILE:
        return event.control_code == kAfdPollControlCode &&
            (event.flags & YDDR_WINAPI_EVENT_FLAG_FAILED) == 0 &&
            ((event.flags & YDDR_WINAPI_EVENT_FLAG_PENDING) != 0 ||
                event.correlation_id != 0);
    case YDDR_WINAPI_API_NT_CANCEL_IO_FILE_EX:
        return event.control_code == kAfdPollControlCode &&
            event.related_api == YDDR_WINAPI_API_NT_DEVICE_IO_CONTROL_FILE &&
            (event.flags & YDDR_WINAPI_EVENT_FLAG_EXPECTED) != 0;
    case YDDR_WINAPI_API_GET_QUEUED_COMPLETION_STATUS:
    case YDDR_WINAPI_API_GET_QUEUED_COMPLETION_STATUS_EX:
        return event.control_code == kAfdPollControlCode &&
            event.related_api == YDDR_WINAPI_API_NT_DEVICE_IO_CONTROL_FILE &&
            (event.flags & YDDR_WINAPI_EVENT_FLAG_COMPLETION) != 0 &&
            ((event.flags & YDDR_WINAPI_EVENT_FLAG_FAILED) == 0 ||
                (event.flags & YDDR_WINAPI_EVENT_FLAG_EXPECTED) != 0);
    default:
        return false;
    }
}

size_t aggregation_key(const YddrWinApiEvent& event) noexcept {
    if ((event.flags & YDDR_WINAPI_EVENT_FLAG_DEVICE_COMMAND) == 0) {
        return 0;
    }
    if (event.control_code != kYumeDiskAppCommandControlCode) {
        return kInvalidAggregationKey;
    }
    for (size_t index = 1; index < kDeviceCommands.size(); ++index) {
        if (event.device_command == kDeviceCommands[index]) {
            return index;
        }
    }
    return kInvalidAggregationKey;
}

bool normal_completion_event(const YddrWinApiEvent& event) noexcept {
    switch (event.api) {
    case YDDR_WINAPI_API_GET_OVERLAPPED_RESULT:
    case YDDR_WINAPI_API_GET_QUEUED_COMPLETION_STATUS:
    case YDDR_WINAPI_API_GET_QUEUED_COMPLETION_STATUS_EX:
        return (event.flags & YDDR_WINAPI_EVENT_FLAG_COMPLETION) != 0 &&
            (event.flags & YDDR_WINAPI_EVENT_FLAG_FAILED) == 0;
    default:
        return false;
    }
}

bool normal_file_io_event(const YddrWinApiEvent& event) noexcept {
    switch (event.api) {
    case YDDR_WINAPI_API_READ_FILE:
    case YDDR_WINAPI_API_WRITE_FILE:
    case YDDR_WINAPI_API_READ_FILE_EX:
    case YDDR_WINAPI_API_WRITE_FILE_EX:
    case YDDR_WINAPI_API_NT_READ_FILE:
    case YDDR_WINAPI_API_NT_WRITE_FILE:
        return (event.flags & YDDR_WINAPI_EVENT_FLAG_FAILED) == 0 ||
            (event.flags & YDDR_WINAPI_EVENT_FLAG_PENDING) != 0;
    default:
        return false;
    }
}

bool eligible(
    const YddrWinApiEvent& event,
    bool preserve_detail,
    size_t key) noexcept {
    if (preserve_detail || event.event_kind != YDDR_WINAPI_EVENT_API_RETURN ||
        event.api <= YDDR_WINAPI_API_NONE || event.api >= EventAggregator::kApiCount ||
        (event.flags & kAlwaysForbiddenFlags) != 0) {
        return false;
    }
    if ((event.flags & YDDR_WINAPI_EVENT_FLAG_DEVICE_COMMAND) != 0) {
        if (key == 0 || key == kInvalidAggregationKey) {
            return false;
        }
        const bool terminal_failure =
            (event.flags & YDDR_WINAPI_EVENT_FLAG_FAILED) != 0 &&
            (event.flags & YDDR_WINAPI_EVENT_FLAG_PENDING) == 0 &&
            (event.flags & YDDR_WINAPI_EVENT_FLAG_EXPECTED) == 0;
        return !terminal_failure;
    }
    if (readiness_event(event)) {
        return true;
    }
    if (event.api == YDDR_WINAPI_API_GET_LAST_ERROR &&
        event.raw_error == ERROR_SUCCESS) {
        return true;
    }
    if (normal_completion_event(event)) {
        return true;
    }
    if (normal_file_io_event(event)) {
        return true;
    }
    if (event.api == YDDR_WINAPI_API_POST_QUEUED_COMPLETION_STATUS &&
        (event.flags & YDDR_WINAPI_EVENT_FLAG_FAILED) == 0) {
        return true;
    }
    return
        event.api > YDDR_WINAPI_API_NONE && event.api < EventAggregator::kApiCount &&
        (event.domain == YDDR_WINAPI_DOMAIN_WAIT_SYNC || expected_blocking_api(event.api)) &&
        (event.flags & kStandardForbiddenFlags) == 0;
}

AggregateOutcome classify_outcome(const YddrWinApiEvent& event) noexcept {
    if ((event.flags & YDDR_WINAPI_EVENT_FLAG_EXPECTED) != 0) {
        return AggregateOutcome::Expected;
    }
    if (event.raw_error == kWsaWouldBlock) {
        return AggregateOutcome::WouldBlock;
    }
    if ((event.flags & YDDR_WINAPI_EVENT_FLAG_PENDING) != 0 ||
        event.raw_error == kIoIncomplete) {
        return AggregateOutcome::Pending;
    }
    if (event.raw_error == static_cast<int32_t>(WAIT_TIMEOUT) ||
        (event.api == YDDR_WINAPI_API_SELECT && event.return_value == 0) ||
        ((event.api == YDDR_WINAPI_API_WAIT_FOR_SINGLE_OBJECT ||
             event.api == YDDR_WINAPI_API_WAIT_FOR_SINGLE_OBJECT_EX ||
             event.api == YDDR_WINAPI_API_WAIT_FOR_MULTIPLE_OBJECTS ||
             event.api == YDDR_WINAPI_API_WAIT_FOR_MULTIPLE_OBJECTS_EX) &&
            event.return_value == WAIT_TIMEOUT)) {
        return AggregateOutcome::Timeout;
    }
    if (event.return_value >= WAIT_ABANDONED_0 &&
        event.return_value < WAIT_ABANDONED_0 + MAXIMUM_WAIT_OBJECTS) {
        return AggregateOutcome::Abandoned;
    }
    if (event.return_value == WAIT_IO_COMPLETION) {
        return AggregateOutcome::Alerted;
    }
    return AggregateOutcome::Success;
}

size_t bucket_index(uint16_t api, AggregateOutcome outcome, size_t key) noexcept {
    return
        (static_cast<size_t>(api) * EventAggregator::kOutcomeCount +
            static_cast<size_t>(outcome)) *
            EventAggregator::kAggregationKeyCount +
        key;
}

void update_maximum(std::atomic<uint64_t>& maximum, uint64_t value) noexcept {
    uint64_t current = maximum.load(std::memory_order_relaxed);
    while (current < value &&
        !maximum.compare_exchange_weak(
            current,
            value,
            std::memory_order_relaxed,
            std::memory_order_relaxed)) {
    }
}

} // namespace

void EventAggregator::reset() noexcept {
    for (Bucket& bucket : buckets_) {
        AcquireSRWLockExclusive(&bucket.lock);
        bucket.seen.store(0, std::memory_order_relaxed);
        bucket.count = 0;
        bucket.total_duration = 0;
        bucket.maximum_duration = 0;
        bucket.total_requested_bytes = 0;
        bucket.total_completed_bytes = 0;
        bucket.first_qpc = 0;
        bucket.last_qpc = 0;
        bucket.domain.store(YDDR_WINAPI_DOMAIN_UNKNOWN, std::memory_order_relaxed);
        bucket.contended_count.store(0, std::memory_order_relaxed);
        bucket.contended_total_duration.store(0, std::memory_order_relaxed);
        bucket.contended_maximum_duration.store(0, std::memory_order_relaxed);
        bucket.contended_requested_bytes.store(0, std::memory_order_relaxed);
        bucket.contended_completed_bytes.store(0, std::memory_order_relaxed);
        ReleaseSRWLockExclusive(&bucket.lock);
    }
}

AggregateDisposition EventAggregator::observe(
    YddrWinApiEvent* event,
    uint64_t duration,
    bool preserve_detail) noexcept {
    if (event == nullptr) {
        return AggregateDisposition::NotAggregated;
    }
    const size_t key = aggregation_key(*event);
    if (!eligible(*event, preserve_detail, key)) {
        return AggregateDisposition::NotAggregated;
    }
    const AggregateOutcome outcome = classify_outcome(*event);
    Bucket& bucket = buckets_[bucket_index(event->api, outcome, key)];
    const uint64_t seen = bucket.seen.fetch_add(1, std::memory_order_relaxed) + 1;
    bucket.domain.store(event->domain, std::memory_order_relaxed);
    if (TryAcquireSRWLockExclusive(&bucket.lock) == FALSE) {
        bucket.contended_count.fetch_add(1, std::memory_order_relaxed);
        bucket.contended_total_duration.fetch_add(duration, std::memory_order_relaxed);
        bucket.contended_requested_bytes.fetch_add(
            event->requested_bytes,
            std::memory_order_relaxed);
        bucket.contended_completed_bytes.fetch_add(
            event->completed_bytes,
            std::memory_order_relaxed);
        update_maximum(bucket.contended_maximum_duration, duration);
        return AggregateDisposition::Aggregated;
    }

    bucket.count = saturating_add(bucket.count, 1);
    bucket.total_duration = saturating_add(bucket.total_duration, duration);
    bucket.maximum_duration = std::max(bucket.maximum_duration, duration);
    bucket.total_requested_bytes = saturating_add(
        bucket.total_requested_bytes,
        event->requested_bytes);
    bucket.total_completed_bytes = saturating_add(
        bucket.total_completed_bytes,
        event->completed_bytes);
    bucket.first_qpc = bucket.first_qpc == 0
        ? event->qpc_begin
        : std::min(bucket.first_qpc, event->qpc_begin);
    bucket.last_qpc = std::max(bucket.last_qpc, event->qpc_end);
    const bool sample = seen == 1 || seen % kDetailSampleInterval == 0;
    ReleaseSRWLockExclusive(&bucket.lock);

    if (sample) {
        event->flags |= YDDR_WINAPI_EVENT_FLAG_SAMPLED;
        return AggregateDisposition::Sampled;
    }
    return AggregateDisposition::Aggregated;
}

size_t EventAggregator::flush(
    AggregateSnapshot* snapshots,
    size_t capacity,
    bool wait_for_bucket) noexcept {
    if (snapshots == nullptr || capacity == 0) {
        return 0;
    }
    size_t count = 0;
    for (size_t index = 0; index < buckets_.size(); ++index) {
        if (count >= capacity) {
            break;
        }
        Bucket& bucket = buckets_[index];
        if (wait_for_bucket) {
            AcquireSRWLockExclusive(&bucket.lock);
        } else if (TryAcquireSRWLockExclusive(&bucket.lock) == FALSE) {
            continue;
        }
        const uint64_t contended_count =
            bucket.contended_count.exchange(0, std::memory_order_relaxed);
        const uint64_t contended_duration =
            bucket.contended_total_duration.exchange(0, std::memory_order_relaxed);
        const uint64_t contended_maximum =
            bucket.contended_maximum_duration.exchange(0, std::memory_order_relaxed);
        const uint64_t contended_requested =
            bucket.contended_requested_bytes.exchange(0, std::memory_order_relaxed);
        const uint64_t contended_completed =
            bucket.contended_completed_bytes.exchange(0, std::memory_order_relaxed);
        const uint64_t combined_count = saturating_add(bucket.count, contended_count);
        if (combined_count != 0) {
            const size_t key = index % kAggregationKeyCount;
            const size_t api_outcome = index / kAggregationKeyCount;
            const uint16_t api = static_cast<uint16_t>(api_outcome / kOutcomeCount);
            const auto outcome =
                static_cast<AggregateOutcome>(api_outcome % kOutcomeCount);
            snapshots[count++] = AggregateSnapshot{
                api,
                bucket.domain.load(std::memory_order_relaxed),
                outcome,
                bucket.first_qpc,
                bucket.last_qpc,
                combined_count,
                saturating_add(bucket.total_duration, contended_duration),
                std::max(bucket.maximum_duration, contended_maximum),
                saturating_add(bucket.total_requested_bytes, contended_requested),
                saturating_add(bucket.total_completed_bytes, contended_completed),
                kDeviceCommands[key],
                key != 0,
            };
            bucket.count = 0;
            bucket.total_duration = 0;
            bucket.maximum_duration = 0;
            bucket.total_requested_bytes = 0;
            bucket.total_completed_bytes = 0;
            bucket.first_qpc = 0;
            bucket.last_qpc = 0;
        }
        ReleaseSRWLockExclusive(&bucket.lock);
    }
    return count;
}

} // namespace yddr::winapi
