#include "coverage/registry.h"

#include <algorithm>
#include <cstring>

namespace yddr::winapi {

void CoverageRegistry::begin_session(uint64_t generation) noexcept {
    AcquireSRWLockExclusive(&lock_);
    count_ = 0;
    hooked_.store(0, std::memory_order_relaxed);
    excluded_.store(0, std::memory_order_relaxed);
    unknown_.store(0, std::memory_order_relaxed);
    dynamic_.store(0, std::memory_order_relaxed);
    generation_.store(generation, std::memory_order_release);
    accepting_.store(true, std::memory_order_release);
    for (uint32_t index = 0; index < persistent_count_; ++index) {
        YddrWinApiCoverageRecord record = persistent_[index];
        prepare_record(
            &record,
            generation,
            YDDR_WINAPI_COVERAGE_FLAG_PERSISTED_RESOLUTION);
        (void)add_current_locked(record);
    }
    ReleaseSRWLockExclusive(&lock_);
}

void CoverageRegistry::freeze_session(uint64_t generation) noexcept {
    if (generation_.load(std::memory_order_acquire) == generation) {
        accepting_.store(false, std::memory_order_release);
    }
}

void CoverageRegistry::add_import(YddrWinApiCoverageRecord record) noexcept {
    const uint64_t active_generation = generation_.load(std::memory_order_acquire);
    if (active_generation == 0 || !accepting_.load(std::memory_order_acquire)) {
        return;
    }
    prepare_record(&record, active_generation, 0);
    AcquireSRWLockExclusive(&lock_);
    if (generation_.load(std::memory_order_relaxed) == active_generation &&
        accepting_.load(std::memory_order_relaxed)) {
        (void)add_current_locked(record);
    }
    ReleaseSRWLockExclusive(&lock_);
}

void CoverageRegistry::add_dynamic(YddrWinApiCoverageRecord record) noexcept {
    prepare_record(&record, 0, 0);
    AcquireSRWLockExclusive(&lock_);
    bool persisted = false;
    for (uint32_t index = 0; index < persistent_count_; ++index) {
        if (same_identity(persistent_[index], record)) {
            persisted = true;
            break;
        }
    }
    if (!persisted) {
        if (persistent_count_ < persistent_.size()) {
            persistent_[persistent_count_++] = record;
        } else {
            dropped_.fetch_add(1, std::memory_order_relaxed);
        }
    }
    const uint64_t active_generation = generation_.load(std::memory_order_relaxed);
    if (active_generation != 0 && accepting_.load(std::memory_order_relaxed)) {
        prepare_record(&record, active_generation, 0);
        (void)add_current_locked(record);
    }
    ReleaseSRWLockExclusive(&lock_);
}

uint32_t CoverageRegistry::query(YddrWinApiCoverageQuery* query) const noexcept {
    if (query == nullptr || query->struct_bytes != sizeof(YddrWinApiCoverageQuery) ||
        query->abi.struct_bytes != sizeof(YddrAbiVersion) ||
        query->abi.major != YDDR_ABI_MAJOR || query->abi.minor < YDDR_ABI_MINOR ||
        query->reserved != 0 || (query->capacity != 0 && query->records == nullptr)) {
        return YDDR_WINAPI_RESULT_INVALID_ARGUMENT;
    }
    AcquireSRWLockShared(&lock_);
    const uint64_t active_generation = generation_.load(std::memory_order_relaxed);
    if (query->session_generation != active_generation || active_generation == 0) {
        ReleaseSRWLockShared(&lock_);
        return YDDR_WINAPI_RESULT_INVALID_STATE;
    }
    const uint32_t start = std::min(query->start_index, count_);
    const uint32_t available = count_ - start;
    const uint32_t returned = std::min(query->capacity, available);
    if (returned != 0) {
        __try {
            std::memcpy(
                query->records,
                records_.data() + start,
                static_cast<size_t>(returned) * sizeof(YddrWinApiCoverageRecord));
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            ReleaseSRWLockShared(&lock_);
            return YDDR_WINAPI_RESULT_INVALID_ARGUMENT;
        }
    }
    query->returned = returned;
    query->total = count_;
    query->dropped = dropped_.load(std::memory_order_relaxed);
    ReleaseSRWLockShared(&lock_);
    return YDDR_WINAPI_RESULT_OK;
}

uint64_t CoverageRegistry::generation() const noexcept {
    return generation_.load(std::memory_order_acquire);
}

uint64_t CoverageRegistry::dropped() const noexcept {
    return dropped_.load(std::memory_order_acquire);
}

uint32_t CoverageRegistry::total() const noexcept {
    AcquireSRWLockShared(&lock_);
    const uint32_t value = count_;
    ReleaseSRWLockShared(&lock_);
    return value;
}

uint32_t CoverageRegistry::hooked() const noexcept {
    return hooked_.load(std::memory_order_acquire);
}

uint32_t CoverageRegistry::excluded() const noexcept {
    return excluded_.load(std::memory_order_acquire);
}

uint32_t CoverageRegistry::unknown() const noexcept {
    return unknown_.load(std::memory_order_acquire);
}

uint32_t CoverageRegistry::dynamic() const noexcept {
    return dynamic_.load(std::memory_order_acquire);
}

bool CoverageRegistry::same_identity(
    const YddrWinApiCoverageRecord& left,
    const YddrWinApiCoverageRecord& right) noexcept {
    return left.source == right.source &&
        left.product_module_base == right.product_module_base &&
        _stricmp(left.imported_module, right.imported_module) == 0 &&
        _stricmp(left.function, right.function) == 0;
}

void CoverageRegistry::prepare_record(
    YddrWinApiCoverageRecord* record,
    uint64_t generation,
    uint16_t extra_flags) noexcept {
    if (record == nullptr) {
        return;
    }
    record->struct_bytes = sizeof(YddrWinApiCoverageRecord);
    record->schema_major = YDDR_WINAPI_EVENT_SCHEMA_MAJOR;
    record->schema_minor = YDDR_WINAPI_EVENT_SCHEMA_MINOR;
    record->reserved = 0;
    record->session_generation = generation;
    record->flags = static_cast<uint16_t>(record->flags | extra_flags);
    record->product_module[std::size(record->product_module) - 1] = '\0';
    record->imported_module[std::size(record->imported_module) - 1] = '\0';
    record->function[std::size(record->function) - 1] = '\0';
}

bool CoverageRegistry::add_current_locked(const YddrWinApiCoverageRecord& record) noexcept {
    for (uint32_t index = 0; index < count_; ++index) {
        if (same_identity(records_[index], record)) {
            return true;
        }
    }
    if (count_ >= records_.size()) {
        dropped_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    records_[count_++] = record;
    update_classification(record);
    return true;
}

void CoverageRegistry::update_classification(
    const YddrWinApiCoverageRecord& record) noexcept {
    if (record.source != YDDR_WINAPI_COVERAGE_SOURCE_IMPORT) {
        dynamic_.fetch_add(1, std::memory_order_relaxed);
    }
    switch (record.classification) {
    case YDDR_WINAPI_COVERAGE_HOOKED:
        hooked_.fetch_add(1, std::memory_order_relaxed);
        break;
    case YDDR_WINAPI_COVERAGE_EXCLUDED:
        excluded_.fetch_add(1, std::memory_order_relaxed);
        break;
    case YDDR_WINAPI_COVERAGE_UNKNOWN:
    case YDDR_WINAPI_COVERAGE_FAILED:
        unknown_.fetch_add(1, std::memory_order_relaxed);
        break;
    default:
        unknown_.fetch_add(1, std::memory_order_relaxed);
        break;
    }
}

} // namespace yddr::winapi
