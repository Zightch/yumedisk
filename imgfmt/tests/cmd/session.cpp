#include "session.h"

#include "io_stdio.h"

#include <imgfmt/imgfmt_raw.h>
#include <imgfmt/imgfmt_vdi.h>

#include <algorithm>
#include <cctype>
#include <cstring>

namespace {

bool equals_ignore_case(const std::string& lhs, const std::string& rhs)
{
    if (lhs.size() != rhs.size()) {
        return false;
    }
    for (std::size_t index = 0; index < lhs.size(); ++index) {
        if (std::tolower(static_cast<unsigned char>(lhs[index])) !=
            std::tolower(static_cast<unsigned char>(rhs[index]))) {
            return false;
        }
    }
    return true;
}

} // namespace

std::string imgfmt_test_status_string(img_status status)
{
    switch (status) {
        case IMG_STATUS_OK: return "ok";
        case IMG_STATUS_USAGE: return "usage";
        case IMG_STATUS_INVALID_ARGUMENT: return "invalid-argument";
        case IMG_STATUS_NOT_FOUND: return "not-found";
        case IMG_STATUS_ALREADY_EXISTS: return "already-exists";
        case IMG_STATUS_IO_ERROR: return "io-error";
        case IMG_STATUS_UNSUPPORTED: return "unsupported";
        case IMG_STATUS_LAYOUT_ERROR: return "layout-error";
        case IMG_STATUS_NO_MEMORY: return "no-memory";
        case IMG_STATUS_NOT_IMPLEMENTED: return "not-implemented";
        case IMG_STATUS_ABORTED: return "aborted";
        default: return "unknown";
    }
}

std::string imgfmt_test_format_string(TestFormatKind format)
{
    switch (format) {
        case TestFormatKind::Raw: return "raw";
        case TestFormatKind::Vdi: return "vdi";
        case TestFormatKind::None:
        default:
            return "none";
    }
}

bool imgfmt_test_parse_format(const std::string& text, TestFormatKind* format)
{
    if (format == nullptr) {
        return false;
    }
    if (equals_ignore_case(text, "raw")) {
        *format = TestFormatKind::Raw;
        return true;
    }
    if (equals_ignore_case(text, "vdi")) {
        *format = TestFormatKind::Vdi;
        return true;
    }
    return false;
}

img_status imgfmt_test_close(TestSession* session)
{
    img_status status = IMG_STATUS_OK;

    if (session == nullptr) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (session->image_file_opened) {
        status = img_file_flush(&session->image_file);
        img_file_close(&session->image_file);
        session->image_file_opened = false;
        if (status != IMG_STATUS_OK) {
            if (session->host_io_opened) {
                img_io_close(&session->host_io);
                session->host_io_opened = false;
            }
            session->format = TestFormatKind::None;
            session->path.clear();
            std::memset(&session->image_file, 0, sizeof(session->image_file));
            std::memset(&session->host_io, 0, sizeof(session->host_io));
            return status;
        }
    }
    if (session->host_io_opened) {
        img_io_close(&session->host_io);
        session->host_io_opened = false;
    }
    session->format = TestFormatKind::None;
    session->path.clear();
    std::memset(&session->image_file, 0, sizeof(session->image_file));
    std::memset(&session->host_io, 0, sizeof(session->host_io));
    return IMG_STATUS_OK;
}

img_status imgfmt_test_open(TestSession* session, TestFormatKind format, const std::string& path)
{
    return imgfmt_test_open_with_create_size(
        session,
        format,
        path,
        false,
        0U,
        false,
        0U,
        false,
        0U,
        false,
        0U);
}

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
    std::uint32_t create_block_extra_bytes)
{
    img_status status;

    if (session == nullptr) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (session->image_file_opened || session->host_io_opened) {
        return IMG_STATUS_ALREADY_EXISTS;
    }

    if ((format == TestFormatKind::Vdi) && has_create_size) {
        status = imgfmt_test_stdio_open_or_create_empty(path.c_str(), &session->host_io);
    } else {
        status = imgfmt_test_stdio_open(path.c_str(), &session->host_io);
    }
    if (status != IMG_STATUS_OK) {
        return status;
    }
    session->host_io_opened = true;

    switch (format) {
        case TestFormatKind::Raw:
            status = imgfmt_raw_file_open(&session->host_io, &session->image_file);
            break;
        case TestFormatKind::Vdi: {
            imgfmt_vdi_file_options options{};

            options.has_create_disk_size = has_create_size ? 1 : 0;
            options.create_disk_size_bytes = create_size_bytes;
            options.has_create_image_type = has_create_image_type ? 1 : 0;
            options.create_image_type = create_image_type;
            options.has_create_block_size = has_create_block_size ? 1 : 0;
            options.create_block_size_bytes = create_block_size_bytes;
            options.has_create_block_extra = has_create_block_extra ? 1 : 0;
            options.create_block_extra_bytes = create_block_extra_bytes;
            status = imgfmt_vdi_file_open_with_options(&session->host_io, &options, &session->image_file);
            break;
        }
        case TestFormatKind::None:
        default:
            status = IMG_STATUS_INVALID_ARGUMENT;
            break;
    }
    if (status != IMG_STATUS_OK) {
        img_io_close(&session->host_io);
        session->host_io_opened = false;
        std::memset(&session->host_io, 0, sizeof(session->host_io));
        return status;
    }

    session->image_file_opened = true;
    session->format = format;
    session->path = path;
    return IMG_STATUS_OK;
}

img_status imgfmt_test_read(TestSession* session, std::uint64_t offset, std::size_t length, std::vector<std::uint8_t>* data)
{
    img_status status;

    if ((session == nullptr) || (data == nullptr)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (!session->image_file_opened) {
        return IMG_STATUS_USAGE;
    }

    data->assign(length, 0U);
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    status = img_file_read_at(&session->image_file, offset, data->data(), length);
    if (status != IMG_STATUS_OK) {
        data->clear();
        return status;
    }
    return IMG_STATUS_OK;
}

img_status imgfmt_test_write(TestSession* session, std::uint64_t offset, const std::vector<std::uint8_t>& data)
{
    if (session == nullptr) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (!session->image_file_opened) {
        return IMG_STATUS_USAGE;
    }
    if (data.empty()) {
        return IMG_STATUS_OK;
    }
    return img_file_write_at(&session->image_file, offset, data.data(), data.size());
}
