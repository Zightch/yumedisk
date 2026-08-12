#include "runtime/event_aggregator.h"

#include <array>
#include <cstdio>

namespace {

using yddr::winapi::AggregateDisposition;
using yddr::winapi::AggregateOutcome;
using yddr::winapi::AggregateSnapshot;
using yddr::winapi::EventAggregator;

constexpr uint32_t kYumeDiskAppCommandControlCode = 0x00222402;
constexpr std::array<uint32_t, 8> kDataCommands{20, 21, 22, 23, 24, 25, 27, 28};

YddrWinApiEvent event(uint16_t api) noexcept {
    YddrWinApiEvent value{};
    value.struct_bytes = sizeof(value);
    value.schema_major = YDDR_WINAPI_EVENT_SCHEMA_MAJOR;
    value.schema_minor = YDDR_WINAPI_EVENT_SCHEMA_MINOR;
    value.event_kind = YDDR_WINAPI_EVENT_API_RETURN;
    value.api = api;
    value.domain = YDDR_WINAPI_DOMAIN_FILE_DEVICE;
    value.qpc_begin = 100;
    value.qpc_end = 125;
    return value;
}

YddrWinApiEvent command_event(uint32_t command) noexcept {
    YddrWinApiEvent value = event(YDDR_WINAPI_API_DEVICE_IO_CONTROL);
    value.flags = YDDR_WINAPI_EVENT_FLAG_DEVICE_COMMAND;
    value.control_code = kYumeDiskAppCommandControlCode;
    value.device_command = command;
    value.requested_bytes = 48;
    value.completed_bytes = 16;
    return value;
}

bool expect(bool condition, const char* message) noexcept {
    if (condition) {
        return true;
    }
    std::fprintf(stderr, "%s\n", message);
    return false;
}

} // namespace

int main() {
    static EventAggregator aggregator;
    aggregator.reset();
    bool valid = true;

    for (uint32_t command : kDataCommands) {
        YddrWinApiEvent first = command_event(command);
        valid &= expect(
            aggregator.observe(&first, 25, false) == AggregateDisposition::Sampled,
            "first normal data command should be sampled");
        valid &= expect(
            (first.flags & YDDR_WINAPI_EVENT_FLAG_SAMPLED) != 0,
            "sampled data command should keep a detail marker");
        YddrWinApiEvent second = command_event(command);
        valid &= expect(
            aggregator.observe(&second, 30, false) == AggregateDisposition::Aggregated,
            "subsequent normal data command should be aggregated");
    }

    YddrWinApiEvent heartbeat = command_event(6);
    valid &= expect(
        aggregator.observe(&heartbeat, 10, false) == AggregateDisposition::NotAggregated,
        "heartbeat must remain a full detail event");
    YddrWinApiEvent unknown = command_event(99);
    valid &= expect(
        aggregator.observe(&unknown, 10, false) == AggregateDisposition::NotAggregated,
        "unknown device commands must remain full detail events");
    YddrWinApiEvent failure = command_event(21);
    failure.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    failure.raw_error = ERROR_GEN_FAILURE;
    valid &= expect(
        aggregator.observe(&failure, 10, false) == AggregateDisposition::NotAggregated,
        "terminal data-command failures must remain full detail events");
    YddrWinApiEvent incident = command_event(21);
    incident.flags |= YDDR_WINAPI_EVENT_FLAG_INCIDENT_ACTIVE;
    valid &= expect(
        aggregator.observe(&incident, 10, false) == AggregateDisposition::NotAggregated,
        "incident data commands must remain full detail events");

    YddrWinApiEvent pending = command_event(20);
    pending.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED | YDDR_WINAPI_EVENT_FLAG_PENDING;
    pending.raw_error = ERROR_IO_PENDING;
    valid &= expect(
        aggregator.observe(&pending, 15, false) == AggregateDisposition::Sampled,
        "normal pending data commands should use the pending aggregate bucket");

    YddrWinApiEvent last_error = event(YDDR_WINAPI_API_GET_LAST_ERROR);
    last_error.domain = YDDR_WINAPI_DOMAIN_ERROR;
    valid &= expect(
        aggregator.observe(&last_error, 1, false) == AggregateDisposition::Sampled,
        "GetLastError success should be aggregated");
    YddrWinApiEvent nonzero_last_error = last_error;
    nonzero_last_error.flags = 0;
    nonzero_last_error.raw_error = ERROR_INVALID_HANDLE;
    valid &= expect(
        aggregator.observe(&nonzero_last_error, 1, false) ==
            AggregateDisposition::NotAggregated,
        "nonzero GetLastError must remain a detail event");
    YddrWinApiEvent pending_last_error = last_error;
    pending_last_error.flags = YDDR_WINAPI_EVENT_FLAG_PENDING;
    pending_last_error.raw_error = ERROR_IO_PENDING;
    valid &= expect(
        aggregator.observe(&pending_last_error, 1, false) ==
            AggregateDisposition::Sampled,
        "GetLastError IO pending should use the pending aggregate bucket");

    YddrWinApiEvent posted = event(YDDR_WINAPI_API_POST_QUEUED_COMPLETION_STATUS);
    posted.completed_bytes = 4096;
    valid &= expect(
        aggregator.observe(&posted, 2, false) == AggregateDisposition::Sampled,
        "successful PostQueuedCompletionStatus should be aggregated");
    YddrWinApiEvent failed_post = posted;
    failed_post.flags = YDDR_WINAPI_EVENT_FLAG_FAILED;
    failed_post.raw_error = ERROR_INVALID_HANDLE;
    valid &= expect(
        aggregator.observe(&failed_post, 2, false) ==
            AggregateDisposition::NotAggregated,
        "failed PostQueuedCompletionStatus must remain a detail event");

    YddrWinApiEvent completion = event(YDDR_WINAPI_API_GET_OVERLAPPED_RESULT);
    completion.flags = YDDR_WINAPI_EVENT_FLAG_COMPLETION;
    valid &= expect(
        aggregator.observe(&completion, 5, false) == AggregateDisposition::Sampled,
        "normal overlapped completion should be aggregated");
    YddrWinApiEvent failed_completion = completion;
    failed_completion.flags =
        YDDR_WINAPI_EVENT_FLAG_COMPLETION | YDDR_WINAPI_EVENT_FLAG_FAILED;
    failed_completion.raw_error = ERROR_INVALID_HANDLE;
    valid &= expect(
        aggregator.observe(&failed_completion, 5, false) ==
            AggregateDisposition::NotAggregated,
        "failed overlapped completion must remain a detail event");

    YddrWinApiEvent read = event(YDDR_WINAPI_API_READ_FILE);
    read.requested_bytes = 4096;
    read.completed_bytes = 4096;
    valid &= expect(
        aggregator.observe(&read, 7, false) == AggregateDisposition::Sampled,
        "normal ReadFile should be aggregated");
    YddrWinApiEvent pending_write = event(YDDR_WINAPI_API_WRITE_FILE);
    pending_write.flags = YDDR_WINAPI_EVENT_FLAG_FAILED | YDDR_WINAPI_EVENT_FLAG_PENDING;
    pending_write.raw_error = ERROR_IO_PENDING;
    pending_write.requested_bytes = 4096;
    valid &= expect(
        aggregator.observe(&pending_write, 8, false) == AggregateDisposition::Sampled,
        "normal pending WriteFile should be aggregated");
    YddrWinApiEvent failed_read = read;
    failed_read.flags = YDDR_WINAPI_EVENT_FLAG_FAILED;
    failed_read.raw_error = ERROR_READ_FAULT;
    valid &= expect(
        aggregator.observe(&failed_read, 9, false) == AggregateDisposition::NotAggregated,
        "terminal ReadFile failure must remain a detail event");
    YddrWinApiEvent slow_read = read;
    slow_read.flags = 0;
    valid &= expect(
        aggregator.observe(&slow_read, 10, true) == AggregateDisposition::NotAggregated,
        "slow ReadFile chosen for detail must not be aggregated");

    static std::array<AggregateSnapshot, EventAggregator::kMaximumSnapshots> snapshots{};
    const size_t count = aggregator.flush(snapshots.data(), snapshots.size(), true);
    size_t data_success = 0;
    size_t data_pending = 0;
    for (size_t index = 0; index < count; ++index) {
        const AggregateSnapshot& snapshot = snapshots[index];
        if (!snapshot.has_device_command) {
            continue;
        }
        valid &= expect(
            snapshot.device_command != 6,
            "heartbeat must never appear in an aggregate snapshot");
        if (snapshot.outcome == AggregateOutcome::Success) {
            ++data_success;
            valid &= expect(snapshot.count == 2, "each data command should keep an exact count");
            valid &= expect(
                snapshot.total_requested_bytes == 96 &&
                    snapshot.total_completed_bytes == 32,
                "data command byte totals should be preserved");
        } else if (snapshot.outcome == AggregateOutcome::Pending) {
            ++data_pending;
            valid &= expect(
                snapshot.device_command == 20 && snapshot.count == 1,
                "pending data command should retain command identity and count");
        }
    }
    valid &= expect(
        data_success == kDataCommands.size(),
        "every known data command should have an independent success bucket");
    valid &= expect(data_pending == 1, "pending data command bucket should be present");

    if (!valid) {
        return 1;
    }
    std::puts("yddr-winapi event aggregator probe passed");
    return 0;
}
