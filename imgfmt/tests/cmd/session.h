#ifndef IMGFMT_TESTS_SESSION_H
#define IMGFMT_TESTS_SESSION_H

#include <img/img_file.h>
#include <img/img_io.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

enum class TestFormatKind {
    None = 0,
    Raw,
    Vdi,
};

struct TestSession {
    img_io host_io{};
    img_file image_file{};
    bool host_io_opened{false};
    bool image_file_opened{false};
    TestFormatKind format{TestFormatKind::None};
    std::string path;
};

std::string imgfmt_test_status_string(img_status status);
std::string imgfmt_test_format_string(TestFormatKind format);
bool imgfmt_test_parse_format(const std::string& text, TestFormatKind* format);

img_status imgfmt_test_open(TestSession* session, TestFormatKind format, const std::string& path);
img_status imgfmt_test_open_with_create_size(
    TestSession* session,
    TestFormatKind format,
    const std::string& path,
    bool has_create_size,
    std::uint64_t create_size_bytes,
    bool has_create_image_type,
    std::uint32_t create_image_type,
    bool has_create_block_size,
    std::uint32_t create_block_size_bytes,
    bool has_create_block_extra,
    std::uint32_t create_block_extra_bytes);
img_status imgfmt_test_close(TestSession* session);
img_status imgfmt_test_read(TestSession* session, std::uint64_t offset, std::size_t length, std::vector<std::uint8_t>* data);
img_status imgfmt_test_write(TestSession* session, std::uint64_t offset, const std::vector<std::uint8_t>& data);
img_status imgfmt_test_fill(TestSession* session, std::uint64_t offset, std::uint64_t length, std::uint8_t value);

#endif
