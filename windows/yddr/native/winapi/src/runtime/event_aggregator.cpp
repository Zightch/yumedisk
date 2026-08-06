#include "runtime/event_aggregator.h"

#include <algorithm>
#include <limits>

namespace yddr::winapi {
namespace {

constexpr uint64_t kDetailSampleInterval = 1024;
constexpr uint32_t kAggregationForbiddenFlags =
    YDDR_WINAPI_EVENT_FLAG_FAILED |
    YDDR_WINAPI_EVENT_FLAG_PENDING |
    YDDR_WINAPI_EVENT_FLAG_COMPLETION |
    YDDR_WINAPI_EVENT_FLAG_STACK |
    YDDR_WINAPI_EVENT_FLAG_INCIDENT_START |
    YDDR_WINAPI_EVENT_FLAG_INCIDENT_ACTIVE |
    YDDR_WINAPI_EVENT_FLAG_NATIVE_STATUS;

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

bool eligible(const YddrWinApiEvent& event, bool preserve_detail) noexcept {
    return !preserve_detail && event.event_kind == YDDR_WINAPI_EVENT_API_RETURN &&
        event.api > YDDR_WINAPI_API_NONE && event.api < EventAggregator::kApiCount &&
        (event.domain == YDDR_WINAPI_DOMAIN_WAIT_SYNC || expected_blocking_api(event.api)) &&
        (event.flags & kAggregationForbiddenFlags) == 0;
}

AggregateOutcome classify_outcome(const YddrWinApiEvent& event) noexcept {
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

size_t bucket_index(uint16_t api, AggregateOutcome outcome) noexcept {
    return static_cast<size_t>(api) * EventAggregator::kOutcomeCount +
        static_cast<size_t>(outcome);
}

} // namespace

void EventAggregator::reset() noexcept {
    for (Bucket& bucket : buckets_) {
        AcquireSRWLockExclusive(&bucket.lock);
        bucket.seen = 0;
        bucket.count = 0;
        bucket.total_duration = 0;
        bucket.maximum_duration = 0;
        bucket.first_qpc = 0;
        bucket.last_qpc = 0;
        bucket.api = YDDR_WINAPI_API_NONE;
        bucket.domain = YDDR_WINAPI_DOMAIN_UNKNOWN;
        bucket.outcome = AggregateOutcome::Success;
        ReleaseSRWLockExclusive(&bucket.lock);
    }
}

AggregateDisposition EventAggregator::observe(
    YddrWinApiEvent* event,
    uint64_t duration,
    bool preserve_detail) noexcept {
    if (event == nullptr || !eligible(*event, preserve_detail)) {
        return AggregateDisposition::NotAggregated;
    }
    const AggregateOutcome outcome = classify_outcome(*event);
    Bucket& bucket = buckets_[bucket_index(event->api, outcome)];
    if (TryAcquireSRWLockExclusive(&bucket.lock) == FALSE) {
        return AggregateDisposition::NotAggregated;
    }

    bucket.api = event->api;
    bucket.domain = event->domain;
    bucket.outcome = outcome;
    bucket.seen = saturating_add(bucket.seen, 1);
    bucket.count = saturating_add(bucket.count, 1);
    bucket.total_duration = saturating_add(bucket.total_duration, duration);
    bucket.maximum_duration = std::max(bucket.maximum_duration, duration);
    bucket.first_qpc = bucket.first_qpc == 0
        ? event->qpc_begin
        : std::min(bucket.first_qpc, event->qpc_begin);
    bucket.last_qpc = std::max(bucket.last_qpc, event->qpc_end);
    const bool sample = bucket.seen == 1 || bucket.seen % kDetailSampleInterval == 0;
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
    for (Bucket& bucket : buckets_) {
        if (count >= capacity) {
            break;
        }
        if (wait_for_bucket) {
            AcquireSRWLockExclusive(&bucket.lock);
        } else if (TryAcquireSRWLockExclusive(&bucket.lock) == FALSE) {
            continue;
        }
        if (bucket.count != 0) {
            snapshots[count++] = AggregateSnapshot{
                bucket.api,
                bucket.domain,
                bucket.outcome,
                bucket.first_qpc,
                bucket.last_qpc,
                bucket.count,
                bucket.total_duration,
                bucket.maximum_duration,
            };
            bucket.count = 0;
            bucket.total_duration = 0;
            bucket.maximum_duration = 0;
            bucket.first_qpc = 0;
            bucket.last_qpc = 0;
        }
        ReleaseSRWLockExclusive(&bucket.lock);
    }
    return count;
}

} // namespace yddr::winapi
