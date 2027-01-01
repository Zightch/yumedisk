#ifndef YUMEDISK_MKFS_TEST_MEMORY_BYTEIO_H
#define YUMEDISK_MKFS_TEST_MEMORY_BYTEIO_H

#include <byteio.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

struct ByteIoOp {
    enum Kind { Read, Write, Fill, Flush };
    Kind kind;
    uint64_t offset;
    uint64_t length;
    uint8_t value;
    byteio_status status;
};

/*
 * Recording in-memory ByteIO with guard sentinels before and after the
 * logical capacity. It implements the common ByteIO ABI only; tests inject
 * failures through flags and hooks on the provider callbacks.
 */
class MemoryByteIO {
public:
    static constexpr uint64_t kGuardBytes = 4096U;
    static constexpr uint8_t kGuardValue = 0xA5U;

    explicit MemoryByteIO(uint64_t size_bytes, uint64_t guard_bytes = kGuardBytes)
        : size_bytes_(size_bytes),
          guard_bytes_(guard_bytes),
          data_(static_cast<size_t>(size_bytes + (guard_bytes * 2U)), kGuardValue)
    {
        std::memset(data_.data() + guard_bytes_, 0, static_cast<size_t>(size_bytes));
        io_ = make_descriptor();
    }

    MemoryByteIO(const MemoryByteIO&) = delete;
    MemoryByteIO& operator=(const MemoryByteIO&) = delete;

    byteio* descriptor() { return &io_; }
    uint64_t size() const { return size_bytes_; }
    uint64_t guard() const { return guard_bytes_; }

    uint8_t* logical() { return data_.data() + guard_bytes_; }
    const uint8_t* logical() const { return data_.data() + guard_bytes_; }
    uint8_t byte_at(uint64_t offset) const
    {
        return logical()[static_cast<size_t>(offset)];
    }
    void set_byte(uint64_t offset, uint8_t value)
    {
        logical()[static_cast<size_t>(offset)] = value;
    }
    void fill_logical(uint8_t value)
    {
        std::memset(logical(), static_cast<int>(value), static_cast<size_t>(size_bytes_));
    }
    void write_direct(uint64_t offset, const void* bytes, uint64_t length)
    {
        std::memcpy(logical() + offset, bytes, static_cast<size_t>(length));
    }
    void read_direct(uint64_t offset, void* bytes, uint64_t length) const
    {
        std::memcpy(bytes, logical() + offset, static_cast<size_t>(length));
    }

    bool guards_intact() const
    {
        for (uint64_t i = 0U; i < guard_bytes_; ++i) {
            if (data_[static_cast<size_t>(i)] != kGuardValue) {
                return false;
            }
            if (data_[static_cast<size_t>(guard_bytes_ + size_bytes_ + i)] != kGuardValue) {
                return false;
            }
        }
        return true;
    }

    bool range_has_value(uint64_t offset, uint64_t length, uint8_t value) const
    {
        if ((offset > size_bytes_) || (length > (size_bytes_ - offset))) {
            return false;
        }
        for (uint64_t index = 0U; index < length; ++index) {
            if (logical()[static_cast<size_t>(offset + index)] != value) {
                return false;
            }
        }
        return true;
    }

    uint64_t count_ops(ByteIoOp::Kind kind) const
    {
        uint64_t count = 0U;
        for (const ByteIoOp& op : ops) {
            if (op.kind == kind) {
                count += 1U;
            }
        }
        return count;
    }

    bool has_successful_write_outside(uint64_t start, uint64_t end) const
    {
        for (const ByteIoOp& op : ops) {
            if ((op.status != BYTEIO_STATUS_OK) ||
                ((op.kind != ByteIoOp::Write) && (op.kind != ByteIoOp::Fill))) {
                continue;
            }
            if (op.length == 0U) {
                continue;
            }
            if ((op.offset < start) || ((op.offset + op.length) > end)) {
                return true;
            }
        }
        return false;
    }

    bool read_only = false;
    bool fail_read = false;
    bool fail_write = false;
    bool fail_fill = false;
    bool fail_flush = false;
    std::function<byteio_status(uint64_t offset, uint64_t length, const void* data)> write_hook;
    std::function<byteio_status(uint64_t offset, uint64_t length)> fill_hook;
    std::function<byteio_status(uint64_t offset, uint64_t length)> read_hook;
    std::function<byteio_status()> flush_hook;
    uint64_t flush_count = 0U;
    std::vector<ByteIoOp> ops;

private:
    byteio make_descriptor()
    {
        byteio io{};
        io.abi_version = BYTEIO_ABI_VERSION;
        io.struct_size = static_cast<uint32_t>(sizeof(io));
        io.context = this;
        io.size_bytes = size_bytes_;
        io.read_at = read_callback;
        io.write_at = write_callback;
        io.fill_range = fill_callback;
        io.flush = flush_callback;
        return io;
    }

    static byteio_status range_check(
        const MemoryByteIO* memory,
        uint64_t offset,
        uint64_t length)
    {
        if (memory == nullptr) {
            return BYTEIO_STATUS_INVALID_STATE;
        }
        if ((offset > memory->size_bytes_) ||
            (length > (memory->size_bytes_ - offset))) {
            return BYTEIO_STATUS_OUT_OF_RANGE;
        }
        return BYTEIO_STATUS_OK;
    }

    static byteio_status BYTEIO_CALL read_callback(
        byteio* descriptor,
        uint64_t offset,
        void* buffer,
        uint64_t length)
    {
        MemoryByteIO* memory = (descriptor != nullptr) ? (MemoryByteIO*)descriptor->context : nullptr;
        byteio_status status = range_check(memory, offset, length);

        if (status != BYTEIO_STATUS_OK) {
            return status;
        }
        if (length == 0U) {
            return BYTEIO_STATUS_OK;
        }
        if (buffer == nullptr) {
            return BYTEIO_STATUS_INVALID_ARGUMENT;
        }
        if (memory->fail_read) {
            status = BYTEIO_STATUS_IO_ERROR;
        } else if (memory->read_hook) {
            status = memory->read_hook(offset, length);
        }
        if (status == BYTEIO_STATUS_OK) {
            std::memcpy(buffer, memory->logical() + offset, static_cast<size_t>(length));
        }
        memory->ops.push_back({ ByteIoOp::Read, offset, length, 0U, status });
        return status;
    }

    static byteio_status BYTEIO_CALL write_callback(
        byteio* descriptor,
        uint64_t offset,
        const void* data,
        uint64_t length)
    {
        MemoryByteIO* memory = (descriptor != nullptr) ? (MemoryByteIO*)descriptor->context : nullptr;
        byteio_status status = range_check(memory, offset, length);

        if (status != BYTEIO_STATUS_OK) {
            return status;
        }
        if (length == 0U) {
            return BYTEIO_STATUS_OK;
        }
        if (data == nullptr) {
            return BYTEIO_STATUS_INVALID_ARGUMENT;
        }
        if (memory->read_only) {
            status = BYTEIO_STATUS_READ_ONLY;
        } else if (memory->fail_write) {
            status = BYTEIO_STATUS_IO_ERROR;
        } else if (memory->write_hook) {
            status = memory->write_hook(offset, length, data);
        }
        if (status == BYTEIO_STATUS_OK) {
            std::memcpy(memory->logical() + offset, data, static_cast<size_t>(length));
        }
        memory->ops.push_back({ ByteIoOp::Write, offset, length, 0U, status });
        return status;
    }

    static byteio_status BYTEIO_CALL fill_callback(
        byteio* descriptor,
        uint64_t offset,
        uint64_t length,
        uint8_t value)
    {
        MemoryByteIO* memory = (descriptor != nullptr) ? (MemoryByteIO*)descriptor->context : nullptr;
        byteio_status status = range_check(memory, offset, length);

        if (status != BYTEIO_STATUS_OK) {
            return status;
        }
        if (length == 0U) {
            return BYTEIO_STATUS_OK;
        }
        if (memory->read_only) {
            status = BYTEIO_STATUS_READ_ONLY;
        } else if (memory->fail_fill) {
            status = BYTEIO_STATUS_IO_ERROR;
        } else if (memory->fill_hook) {
            status = memory->fill_hook(offset, length);
        }
        if (status == BYTEIO_STATUS_OK) {
            std::memset(memory->logical() + offset, static_cast<int>(value), static_cast<size_t>(length));
        }
        memory->ops.push_back({ ByteIoOp::Fill, offset, length, value, status });
        return status;
    }

    static byteio_status BYTEIO_CALL flush_callback(byteio* descriptor)
    {
        MemoryByteIO* memory = (descriptor != nullptr) ? (MemoryByteIO*)descriptor->context : nullptr;
        byteio_status status = BYTEIO_STATUS_OK;

        if (memory == nullptr) {
            return BYTEIO_STATUS_INVALID_STATE;
        }
        memory->flush_count += 1U;
        if (memory->fail_flush) {
            status = BYTEIO_STATUS_IO_ERROR;
        } else if (memory->flush_hook) {
            status = memory->flush_hook();
        }
        memory->ops.push_back({ ByteIoOp::Flush, 0U, 0U, 0U, status });
        return status;
    }

    uint64_t size_bytes_;
    uint64_t guard_bytes_;
    std::vector<uint8_t> data_;
    byteio io_{};
};

inline uint16_t load_le16(const uint8_t* bytes)
{
    return static_cast<uint16_t>(
        static_cast<uint16_t>(bytes[0]) |
        (static_cast<uint16_t>(bytes[1]) << 8U));
}

inline uint32_t load_le32(const uint8_t* bytes)
{
    return static_cast<uint32_t>(bytes[0]) |
           (static_cast<uint32_t>(bytes[1]) << 8U) |
           (static_cast<uint32_t>(bytes[2]) << 16U) |
           (static_cast<uint32_t>(bytes[3]) << 24U);
}

inline uint64_t load_le64(const uint8_t* bytes)
{
    return static_cast<uint64_t>(load_le32(bytes)) |
           (static_cast<uint64_t>(load_le32(bytes + 4U)) << 32U);
}

#endif
