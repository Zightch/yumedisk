#include "correlation/pending_table.h"

namespace yddr::winapi {

PendingTable::PendingTable() noexcept = default;

uint64_t PendingTable::add(PendingOperation operation) noexcept {
    uint64_t correlation = next_correlation_.fetch_add(1, std::memory_order_relaxed);
    if (correlation == 0) {
        correlation = next_correlation_.fetch_add(1, std::memory_order_relaxed);
    }
    operation.correlation_id = correlation;

    AcquireSRWLockExclusive(&lock_);
    for (PendingOperation& entry : entries_) {
        if (entry.key == operation.key && entry.generation == operation.generation) {
            entry = operation;
            ReleaseSRWLockExclusive(&lock_);
            return correlation;
        }
    }
    for (PendingOperation& entry : entries_) {
        if (entry.key == 0) {
            entry = operation;
            depth_.fetch_add(1, std::memory_order_relaxed);
            ReleaseSRWLockExclusive(&lock_);
            return correlation;
        }
    }
    ReleaseSRWLockExclusive(&lock_);
    dropped_.fetch_add(1, std::memory_order_relaxed);
    return 0;
}

bool PendingTable::take(
    uint64_t generation,
    uintptr_t key,
    PendingOperation* operation) noexcept {
    if (key == 0 || operation == nullptr) {
        return false;
    }
    AcquireSRWLockExclusive(&lock_);
    for (PendingOperation& entry : entries_) {
        if (entry.generation == generation && entry.key == key) {
            *operation = entry;
            entry = PendingOperation{};
            depth_.fetch_sub(1, std::memory_order_relaxed);
            ReleaseSRWLockExclusive(&lock_);
            return true;
        }
    }
    ReleaseSRWLockExclusive(&lock_);
    return false;
}

bool PendingTable::take_completion(
    uint64_t generation,
    uintptr_t completion_key,
    PendingOperation* operation) noexcept {
    if (completion_key == 0 || operation == nullptr) {
        return false;
    }
    AcquireSRWLockExclusive(&lock_);
    PendingOperation* selected = nullptr;
    for (PendingOperation& entry : entries_) {
        if (entry.generation == generation && entry.key == completion_key) {
            selected = &entry;
            break;
        }
    }
    if (selected == nullptr) {
        for (PendingOperation& entry : entries_) {
            if (entry.generation == generation &&
                entry.completion_key == completion_key) {
                selected = &entry;
                break;
            }
        }
    }
    if (selected != nullptr) {
        *operation = *selected;
        *selected = PendingOperation{};
        depth_.fetch_sub(1, std::memory_order_relaxed);
        ReleaseSRWLockExclusive(&lock_);
        return true;
    }
    ReleaseSRWLockExclusive(&lock_);
    return false;
}

bool PendingTable::mark_cancellation_requested(
    uint64_t generation,
    uintptr_t key,
    uint16_t api,
    uint32_t control_code,
    PendingOperation* operation) noexcept {
    if (key == 0 || operation == nullptr) {
        return false;
    }
    AcquireSRWLockExclusive(&lock_);
    for (PendingOperation& entry : entries_) {
        if (entry.generation == generation && entry.key == key && entry.api == api &&
            entry.control_code == control_code) {
            entry.cancellation_requested = true;
            *operation = entry;
            ReleaseSRWLockExclusive(&lock_);
            return true;
        }
    }
    ReleaseSRWLockExclusive(&lock_);
    return false;
}

uint32_t PendingTable::mark_cancellation_by_key(
    uint64_t generation,
    uintptr_t key,
    PendingOperation* operation) noexcept {
    if (key == 0) {
        return 0;
    }
    AcquireSRWLockExclusive(&lock_);
    uint32_t count = 0;
    for (PendingOperation& entry : entries_) {
        if (entry.generation != generation ||
            (entry.key != key && entry.completion_key != key)) {
            continue;
        }
        entry.cancellation_requested = true;
        if (count == 0 && operation != nullptr) {
            *operation = entry;
        }
        ++count;
    }
    ReleaseSRWLockExclusive(&lock_);
    return count;
}

uint32_t PendingTable::mark_cancellation_by_object(
    uint64_t generation,
    uintptr_t object,
    uint32_t thread_id,
    PendingOperation* operation) noexcept {
    if (object == 0) {
        return 0;
    }
    AcquireSRWLockExclusive(&lock_);
    uint32_t count = 0;
    for (PendingOperation& entry : entries_) {
        if (entry.generation != generation || entry.object != object ||
            (thread_id != 0 && entry.thread_id != thread_id)) {
            continue;
        }
        entry.cancellation_requested = true;
        if (count == 0 && operation != nullptr) {
            *operation = entry;
        }
        ++count;
    }
    ReleaseSRWLockExclusive(&lock_);
    return count;
}

bool PendingTable::take_wait(
    uint64_t generation,
    uintptr_t wait_object,
    PendingOperation* operation) noexcept {
    if (wait_object == 0 || operation == nullptr) {
        return false;
    }
    AcquireSRWLockExclusive(&lock_);
    PendingOperation* selected = nullptr;
    const uint32_t thread_id = GetCurrentThreadId();
    for (PendingOperation& entry : entries_) {
        if (entry.generation != generation || entry.wait_object != wait_object) {
            continue;
        }
        if (selected == nullptr ||
            (entry.thread_id == thread_id && selected->thread_id != thread_id) ||
            (entry.thread_id == selected->thread_id &&
             entry.submitted_qpc < selected->submitted_qpc)) {
            selected = &entry;
        }
    }
    if (selected != nullptr) {
        *operation = *selected;
        *selected = PendingOperation{};
        depth_.fetch_sub(1, std::memory_order_relaxed);
        ReleaseSRWLockExclusive(&lock_);
        return true;
    }
    ReleaseSRWLockExclusive(&lock_);
    return false;
}

void PendingTable::clear_object(uint64_t generation, uintptr_t object) noexcept {
    if (object == 0) {
        return;
    }
    AcquireSRWLockExclusive(&lock_);
    for (PendingOperation& entry : entries_) {
        if (entry.generation == generation && entry.object == object) {
            entry = PendingOperation{};
            depth_.fetch_sub(1, std::memory_order_relaxed);
        }
    }
    ReleaseSRWLockExclusive(&lock_);
}

void PendingTable::clear_generation(uint64_t generation) noexcept {
    AcquireSRWLockExclusive(&lock_);
    for (PendingOperation& entry : entries_) {
        if (entry.generation == generation) {
            entry = PendingOperation{};
            depth_.fetch_sub(1, std::memory_order_relaxed);
        }
    }
    ReleaseSRWLockExclusive(&lock_);
}

uint32_t PendingTable::depth() const noexcept {
    return depth_.load(std::memory_order_acquire);
}

uint64_t PendingTable::dropped() const noexcept {
    return dropped_.load(std::memory_order_acquire);
}

} // namespace yddr::winapi
