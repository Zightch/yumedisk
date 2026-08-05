#pragma once

#include "yddr_winapi.h"

#include <windows.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace yddr::winapi {

class CoverageRegistry final {
public:
    static constexpr size_t kCapacity = 4096;
    static constexpr size_t kPersistentCapacity = 1024;

    CoverageRegistry() noexcept = default;

    CoverageRegistry(const CoverageRegistry&) = delete;
    CoverageRegistry& operator=(const CoverageRegistry&) = delete;

    void begin_session(uint64_t generation) noexcept;
    void freeze_session(uint64_t generation) noexcept;
    void add_import(YddrWinApiCoverageRecord record) noexcept;
    void add_dynamic(YddrWinApiCoverageRecord record) noexcept;
    uint32_t query(YddrWinApiCoverageQuery* query) const noexcept;

    uint64_t generation() const noexcept;
    uint64_t dropped() const noexcept;
    uint32_t total() const noexcept;
    uint32_t hooked() const noexcept;
    uint32_t excluded() const noexcept;
    uint32_t unknown() const noexcept;
    uint32_t dynamic() const noexcept;

private:
    static bool same_identity(
        const YddrWinApiCoverageRecord& left,
        const YddrWinApiCoverageRecord& right) noexcept;
    static void prepare_record(
        YddrWinApiCoverageRecord* record,
        uint64_t generation,
        uint16_t extra_flags) noexcept;

    bool add_current_locked(const YddrWinApiCoverageRecord& record) noexcept;
    void update_classification(const YddrWinApiCoverageRecord& record) noexcept;

    mutable SRWLOCK lock_ = SRWLOCK_INIT;
    std::array<YddrWinApiCoverageRecord, kCapacity> records_{};
    std::array<YddrWinApiCoverageRecord, kPersistentCapacity> persistent_{};
    uint32_t count_ = 0;
    uint32_t persistent_count_ = 0;
    std::atomic<uint64_t> generation_{0};
    std::atomic<bool> accepting_{false};
    std::atomic<uint64_t> dropped_{0};
    std::atomic<uint32_t> hooked_{0};
    std::atomic<uint32_t> excluded_{0};
    std::atomic<uint32_t> unknown_{0};
    std::atomic<uint32_t> dynamic_{0};
};

} // namespace yddr::winapi
