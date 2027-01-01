#include "test_util.h"

#include <algorithm>
#include <string>
#include <vector>

extern "C" const img_plugin_desc* yumedisk_img_plugin_entry(void);

namespace {

img_status open_raw_result(
    const std::string& path,
    std::uint32_t flags,
    std::uint64_t create_size,
    img_instance* io,
    img_open_result* result)
{
    img_open_request request{};

    request.path = path.c_str();
    request.open_flags = flags;
    request.create_size_bytes = create_size;
    result->struct_size = static_cast<std::uint32_t>(sizeof(*result));
    result->image_state = IMG_IMAGE_STATE_UNKNOWN;
    return yumedisk_img_plugin_entry()->open(&request, io, result);
}

img_status open_raw(
    const std::string& path,
    std::uint32_t flags,
    std::uint64_t create_size,
    img_instance* io)
{
    img_open_result result{};

    return open_raw_result(path, flags, create_size, io, &result);
}

std::vector<std::uint8_t> read_bytes(img_instance* io, std::uint64_t offset, std::size_t length)
{
    std::vector<std::uint8_t> data(length, 0U);

    if (byteio_read_at(&io->io, offset, data.data(), data.size()) != BYTEIO_STATUS_OK) {
        data.clear();
    }
    return data;
}

bool all_equal(const std::vector<std::uint8_t>& data, std::uint8_t value)
{
    return std::all_of(data.begin(), data.end(), [value](std::uint8_t byte) {
        return byte == value;
    });
}

void test_descriptor()
{
    const img_plugin_desc* desc = yumedisk_img_plugin_entry();

    check(desc != nullptr, "raw plugin returns a descriptor");
    check(desc->abi_version == IMG_PLUGIN_ABI_VERSION, "raw plugin ABI version");
    check(desc->struct_size == sizeof(img_plugin_desc), "raw plugin descriptor size");
    check(desc->extension_count == 2U, "raw plugin declares two extensions");
    check(
        (std::strcmp(desc->extensions[0], ".img") == 0) &&
            (std::strcmp(desc->extensions[1], ".raw") == 0),
        "raw plugin declares .img and .raw");
}

void test_create_read_write_fill_flush()
{
    TempFile file("raw-basic", ".img");
    img_instance io{};
    std::vector<std::uint8_t> pattern(4096U);
    std::vector<std::uint8_t> readback;

    for (std::size_t index = 0U; index < pattern.size(); ++index) {
        pattern[index] = static_cast<std::uint8_t>(index * 7U + 3U);
    }

    check(
        open_raw(
            file.text(),
            IMG_OPEN_FLAG_MUST_CREATE,
            1024U * 1024U,
            &io) == IMG_STATUS_OK,
        "raw creates a 1 MiB logical disk");
    check(io.io.size_bytes == 1024U * 1024U, "raw create size is visible in size_bytes");
    check(file_size_of(file.text()) == 1024U * 1024U, "raw create size matches host file size");

    readback = read_bytes(&io, 0U, 4096U);
    check(all_equal(readback, 0U), "raw created disk reads zero");
    check(byteio_write_at(&io.io, 0U, pattern.data(), pattern.size()) == BYTEIO_STATUS_OK, "raw write at start");
    check(
        byteio_fill_range(&io.io, 1024U * 1024U - 4096U, 4096U, 0xA5U) == BYTEIO_STATUS_OK,
        "raw fill at end");
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "raw flush succeeds");
    img_instance_close(&io);

    check(
        open_raw(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
        "raw reopens existing file");
    check(io.io.size_bytes == 1024U * 1024U, "raw reopened size");
    readback = read_bytes(&io, 0U, pattern.size());
    check(readback == pattern, "raw write survives reopen");
    readback = read_bytes(&io, 1024U * 1024U - 4096U, 4096U);
    check(all_equal(readback, 0xA5U), "raw fill survives reopen");
    img_instance_close(&io);
}

void test_open_policies()
{
    TempFile missing("raw-missing", ".raw");
    TempFile existing("raw-existing", ".raw");
    img_instance io{};
    std::uint8_t byte = 0x5AU;
    std::uint8_t readback = 0U;

    check(
        open_raw(missing.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_NOT_FOUND,
        "raw existing policy reports missing file");
    check(
        open_raw(missing.text(), IMG_OPEN_FLAG_MUST_CREATE, 4096U, &io) == IMG_STATUS_OK,
        "raw must-create creates missing file");
    img_instance_close(&io);
    check(
        open_raw(missing.text(), IMG_OPEN_FLAG_MUST_CREATE, 4096U, &io) == IMG_STATUS_ALREADY_EXISTS,
        "raw must-create rejects existing file");
    check(
        open_raw(missing.text(), IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_MUST_CREATE, 0U, &io) ==
            IMG_STATUS_INVALID_ARGUMENT,
        "raw rejects conflicting create flags");
    check(
        open_raw(missing.text(), IMG_OPEN_FLAG_ALLOW_CREATE | IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) ==
            IMG_STATUS_INVALID_ARGUMENT,
        "raw rejects open-existing with allow-create");
    check(
        open_raw(missing.text(), 1U << 20, 0U, &io) == IMG_STATUS_INVALID_ARGUMENT,
        "raw rejects unknown open flags");

    check(
        open_raw(existing.text(), IMG_OPEN_FLAG_ALLOW_CREATE, 8192U, &io) == IMG_STATUS_OK,
        "raw allow-create creates missing file");
    check(io.io.size_bytes == 8192U, "raw allow-create uses create size");
    check(byteio_write_at(&io.io, 0U, &byte, 1U) == BYTEIO_STATUS_OK, "raw writes marker");
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "raw flush before reopen");
    img_instance_close(&io);

    check(
        open_raw(existing.text(), IMG_OPEN_FLAG_ALLOW_CREATE, 16384U, &io) == IMG_STATUS_OK,
        "raw allow-create opens existing file");
    check(io.io.size_bytes == 8192U, "raw allow-create keeps existing size");
    check(byteio_read_at(&io.io, 0U, &readback, 1U) == BYTEIO_STATUS_OK, "raw reads marker");
    check(readback == byte, "raw allow-create preserves existing data");
    img_instance_close(&io);

    check(
        open_raw(existing.text(), IMG_OPEN_FLAG_MUST_CREATE | IMG_OPEN_FLAG_READ_ONLY, 4096U, &io) ==
            IMG_STATUS_INVALID_ARGUMENT,
        "raw rejects read-only create");
}

void test_read_only()
{
    TempFile file("raw-readonly", ".img");
    img_instance io{};
    std::uint8_t byte = 0x33U;
    std::uint8_t readback = 0U;

    check(
        open_raw(file.text(), IMG_OPEN_FLAG_MUST_CREATE, 4096U, &io) == IMG_STATUS_OK,
        "raw creates file for read-only test");
    check(byteio_write_at(&io.io, 0U, &byte, 1U) == BYTEIO_STATUS_OK, "raw writes before read-only");
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "raw flush before read-only");
    img_instance_close(&io);

    check(
        open_raw(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_READ_ONLY, 0U, &io) ==
            IMG_STATUS_OK,
        "raw opens read-only");
    check(byteio_read_at(&io.io, 0U, &readback, 1U) == BYTEIO_STATUS_OK, "raw read-only read");
    check(readback == byte, "raw read-only data matches");
    check(byteio_write_at(&io.io, 0U, &byte, 1U) == BYTEIO_STATUS_READ_ONLY, "raw read-only rejects write");
    check(byteio_fill_range(&io.io, 0U, 1U, 0U) == BYTEIO_STATUS_READ_ONLY, "raw read-only rejects fill");
    check(img_instance_resize(&io, 8192U) == IMG_STATUS_UNSUPPORTED, "raw read-only rejects resize");
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "raw read-only flush succeeds");
    img_instance_close(&io);
}

void test_bounds()
{
    TempFile file("raw-bounds", ".img");
    img_instance io{};
    std::uint8_t byte = 0x77U;
    std::uint8_t readback = 0U;
    const std::uint64_t size = 4096U;

    check(
        open_raw(file.text(), IMG_OPEN_FLAG_MUST_CREATE, size, &io) == IMG_STATUS_OK,
        "raw creates bounds test file");
    check(byteio_read_at(&io.io, size, &readback, 0U) == BYTEIO_STATUS_OK, "raw zero-length read at end");
    check(byteio_write_at(&io.io, size, &byte, 0U) == BYTEIO_STATUS_OK, "raw zero-length write at end");
    check(byteio_fill_range(&io.io, size, 0U, 0U) == BYTEIO_STATUS_OK, "raw zero-length fill at end");
    check(byteio_read_at(&io.io, size, &readback, 1U) == BYTEIO_STATUS_OUT_OF_RANGE, "raw read at end is rejected");
    check(byteio_write_at(&io.io, size, &byte, 1U) == BYTEIO_STATUS_OUT_OF_RANGE, "raw write at end is rejected");
    check(
        byteio_write_at(&io.io, size - 1U, &byte, 2U) == BYTEIO_STATUS_OUT_OF_RANGE,
        "raw write crossing end is rejected");
    check(byteio_fill_range(&io.io, size - 1U, 2U, 0U) == BYTEIO_STATUS_OUT_OF_RANGE, "raw fill crossing end is rejected");
    check(byteio_read_at(&io.io, size + 1U, &readback, 0U) == BYTEIO_STATUS_OUT_OF_RANGE, "raw read beyond end is rejected");
    check(file_size_of(file.text()) == size, "raw out-of-range writes do not extend host file");
    img_instance_close(&io);
}

void test_resize()
{
    TempFile file("raw-resize", ".img");
    img_instance io{};
    std::vector<std::uint8_t> head(4096U, 0x11U);
    std::vector<std::uint8_t> tail(4096U, 0x22U);
    std::vector<std::uint8_t> readback;

    check(
        open_raw(file.text(), IMG_OPEN_FLAG_MUST_CREATE, 65536U, &io) == IMG_STATUS_OK,
        "raw creates resize test file");
    check(byteio_write_at(&io.io, 0U, head.data(), head.size()) == BYTEIO_STATUS_OK, "raw writes resize head");
    check(
        byteio_write_at(&io.io, 65536U - 4096U, tail.data(), tail.size()) == BYTEIO_STATUS_OK,
        "raw writes resize tail");
    check(img_instance_resize(&io, 65536U) == IMG_STATUS_OK, "raw resize to same size succeeds");

    check(img_instance_resize(&io, 131072U) == IMG_STATUS_OK, "raw expands to 128 KiB");
    check(io.io.size_bytes == 131072U, "raw expand updates size_bytes");
    check(file_size_of(file.text()) == 131072U, "raw expand updates host file size");
    readback = read_bytes(&io, 0U, 4096U);
    check(readback == head, "raw expand preserves old head data");
    readback = read_bytes(&io, 65536U - 4096U, 4096U);
    check(readback == tail, "raw expand preserves old tail data");
    readback = read_bytes(&io, 65536U, 65536U);
    check(all_equal(readback, 0U), "raw expanded range reads zero");
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "raw flush after expand");
    img_instance_close(&io);

    check(
        open_raw(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
        "raw reopens after expand");
    check(io.io.size_bytes == 131072U, "raw reopened expanded size");
    readback = read_bytes(&io, 65536U, 4096U);
    check(all_equal(readback, 0U), "raw expanded range stays zero after reopen");
    img_instance_close(&io);

    check(
        open_raw(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
        "raw opens for shrink");
    check(img_instance_resize(&io, 32768U) == IMG_STATUS_OK, "raw shrinks to 32 KiB");
    check(io.io.size_bytes == 32768U, "raw shrink updates size_bytes");
    check(file_size_of(file.text()) == 32768U, "raw shrink updates host file size");
    readback = read_bytes(&io, 0U, 4096U);
    check(readback == head, "raw shrink preserves head data");
    readback = read_bytes(&io, 32768U, 1U);
    check(readback.empty(), "raw shrink rejects read past new end");
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "raw flush after shrink");
    img_instance_close(&io);

    check(
        open_raw(file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
        "raw reopens after shrink");
    check(io.io.size_bytes == 32768U, "raw reopened shrunk size");
    img_instance_close(&io);
}

void test_empty_create()
{
    TempFile file("raw-empty", ".raw");
    img_instance io{};
    std::uint8_t byte = 1U;

    check(
        open_raw(file.text(), IMG_OPEN_FLAG_MUST_CREATE, 0U, &io) == IMG_STATUS_OK,
        "raw creates empty logical disk");
    check(io.io.size_bytes == 0U, "raw empty disk size");
    check(byteio_read_at(&io.io, 0U, &byte, 0U) == BYTEIO_STATUS_OK, "raw empty disk zero-length read");
    check(byteio_read_at(&io.io, 0U, &byte, 1U) == BYTEIO_STATUS_OUT_OF_RANGE, "raw empty disk rejects read");
    img_instance_close(&io);
}

void test_utf8_path()
{
    std::filesystem::path path = temp_directory() /
        std::filesystem::u8path(std::string("mkfs-test-utf8-") + unique_suffix() + u8"-磁盘.raw");
    std::string utf8_path = path.u8string();
    img_instance io{};
    std::uint8_t byte = 0x42U;
    std::uint8_t readback = 0U;

    check(
        open_raw(utf8_path, IMG_OPEN_FLAG_MUST_CREATE, 4096U, &io) == IMG_STATUS_OK,
        "raw creates a file with a UTF-8 path");
    check(byteio_write_at(&io.io, 0U, &byte, 1U) == BYTEIO_STATUS_OK, "raw writes UTF-8 path file");
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "raw flushes UTF-8 path file");
    img_instance_close(&io);

    check(
        open_raw(utf8_path, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK,
        "raw reopens a file with a UTF-8 path");
    check(byteio_read_at(&io.io, 0U, &readback, 1U) == BYTEIO_STATUS_OK, "raw reads UTF-8 path file");
    check(readback == byte, "raw UTF-8 path data matches");
    img_instance_close(&io);
    std::error_code error;
    std::filesystem::remove(path, error);
}

void test_open_result_matrix()
{
    TempFile clean("raw-result-clean", ".raw");
    TempFile missing("raw-result-create", ".raw");
    img_instance io{};
    img_open_result result{};

    check(
        open_raw_result(clean.text(), IMG_OPEN_FLAG_MUST_CREATE, 4096U, &io, &result) ==
                IMG_STATUS_OK &&
            result.image_state == IMG_IMAGE_STATE_CLEAN,
        "raw create reports clean");
    img_instance_close(&io);
    check(
        open_raw_result(clean.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io, &result) ==
                IMG_STATUS_OK &&
            result.image_state == IMG_IMAGE_STATE_CLEAN,
        "raw clean open reports clean");
    img_instance_close(&io);
    check(
        open_raw_result(
            clean.text(),
            IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
            0U,
            &io,
            &result) == IMG_STATUS_OK &&
            result.image_state == IMG_IMAGE_STATE_CLEAN,
        "raw writable SAFE_REPAIR on clean image reports clean");
    img_instance_close(&io);
    check(
        open_raw_result(
            clean.text(),
            IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_READ_ONLY |
                IMG_OPEN_FLAG_SAFE_REPAIR,
            0U,
            &io,
            &result) == IMG_STATUS_OK &&
            result.image_state == IMG_IMAGE_STATE_CLEAN,
        "raw read-only SAFE_REPAIR on clean image reports clean");
    {
        std::uint8_t byte = 0x5AU;  // NOLINT

        check(byteio_write_at(&io.io, 0U, &byte, 1U) == BYTEIO_STATUS_READ_ONLY,
            "raw read-only SAFE_REPAIR still rejects writes");
    }
    img_instance_close(&io);
    check(
        open_raw_result(
            clean.text(),
            IMG_OPEN_FLAG_MUST_CREATE | IMG_OPEN_FLAG_SAFE_REPAIR,
            4096U,
            &io,
            &result) == IMG_STATUS_UNSUPPORTED &&
            result.image_state == IMG_IMAGE_STATE_UNKNOWN,
        "raw MUST_CREATE with SAFE_REPAIR rejects existing file");
    check(
        open_raw_result(
            missing.text(),
            IMG_OPEN_FLAG_MUST_CREATE | IMG_OPEN_FLAG_SAFE_REPAIR,
            4096U,
            &io,
            &result) == IMG_STATUS_UNSUPPORTED &&
            result.image_state == IMG_IMAGE_STATE_UNKNOWN,
        "raw MUST_CREATE with SAFE_REPAIR returns unsupported");
    check(!std::filesystem::exists(missing.path()),
        "raw MUST_CREATE with SAFE_REPAIR creates no file");
    check(
        open_raw_result(missing.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io, &result) ==
                IMG_STATUS_NOT_FOUND &&
            result.image_state == IMG_IMAGE_STATE_UNKNOWN,
        "raw missing file reports unknown");

    {
        img_open_request request{};
        img_plugin_desc const* desc = yumedisk_img_plugin_entry();
        img_instance raw_io{};

        request.path = clean.text().c_str();
        request.open_flags = IMG_OPEN_FLAG_OPEN_EXISTING;
        check(desc->open(&request, &raw_io, nullptr) == IMG_STATUS_INVALID_ARGUMENT,
            "raw rejects null result");
        result.struct_size = static_cast<std::uint32_t>(sizeof(result) - 1U);
        check(desc->open(&request, &raw_io, &result) == IMG_STATUS_INVALID_ARGUMENT,
            "raw rejects wrong result struct size");
    }
}

} // namespace

int main()
{
    test_descriptor();
    check_exclusive_create(open_raw);
    test_create_read_write_fill_flush();
    test_open_policies();
    test_read_only();
    test_bounds();
    test_resize();
    test_empty_create();
    test_utf8_path();
    test_open_result_matrix();
    return test_report();
}
