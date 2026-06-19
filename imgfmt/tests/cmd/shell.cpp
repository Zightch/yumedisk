#include "shell.h"

#include "session.h"

#include <imgfmt/imgfmt_vdi.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

namespace {

std::string trim(const std::string& text)
{
    std::size_t start = 0;
    std::size_t end = text.size();

    while ((start < end) && std::isspace(static_cast<unsigned char>(text[start]))) {
        ++start;
    }
    while ((end > start) && std::isspace(static_cast<unsigned char>(text[end - 1U]))) {
        --end;
    }
    return text.substr(start, end - start);
}

std::vector<std::string> tokenize_command_line(const std::string& line, std::string* error)
{
    std::vector<std::string> tokens;
    std::string current;
    bool in_quotes = false;

    for (std::size_t index = 0; index < line.size(); ++index) {
        const char ch = line[index];

        if (in_quotes) {
            if (ch == '\\') {
                if ((index + 1U) >= line.size()) {
                    current.push_back(ch);
                    continue;
                }
                const char next = line[index + 1U];
                switch (next) {
                    case 'n': current.push_back('\n'); ++index; break;
                    case 'r': current.push_back('\r'); ++index; break;
                    case 't': current.push_back('\t'); ++index; break;
                    case '\\': current.push_back('\\'); ++index; break;
                    case '"': current.push_back('"'); ++index; break;
                    default:
                        current.push_back(ch);
                        break;
                }
                continue;
            }
            if (ch == '"') {
                in_quotes = false;
                continue;
            }
            current.push_back(ch);
            continue;
        }

        if (std::isspace(static_cast<unsigned char>(ch))) {
            if (!current.empty()) {
                tokens.push_back(current);
                current.clear();
            }
            continue;
        }
        if (ch == '"') {
            in_quotes = true;
            continue;
        }
        current.push_back(ch);
    }

    if (in_quotes) {
        if (error != nullptr) {
            *error = "unterminated quote";
        }
        return {};
    }
    if (!current.empty()) {
        tokens.push_back(current);
    }
    return tokens;
}

bool parse_u64_text(const std::string& text, std::uint64_t* value)
{
    std::size_t consumed = 0;
    std::uint64_t parsed = 0;

    if ((value == nullptr) || text.empty()) {
        return false;
    }
    try {
        parsed = std::stoull(text, &consumed, 0);
    } catch (...) {
        return false;
    }
    if (consumed != text.size()) {
        return false;
    }
    *value = parsed;
    return true;
}

bool parse_size_text(const std::string& text, std::size_t* value)
{
    std::uint64_t parsed = 0;

    if ((value == nullptr) || !parse_u64_text(text, &parsed)) {
        return false;
    }
    if (parsed > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())) {
        return false;
    }
    *value = static_cast<std::size_t>(parsed);
    return true;
}

bool split_key_value(const std::string& text, std::string* key, std::string* value)
{
    const std::size_t pos = text.find('=');

    if ((key == nullptr) || (value == nullptr) || (pos == std::string::npos) || (pos == 0U)) {
        return false;
    }
    *key = text.substr(0, pos);
    *value = text.substr(pos + 1U);
    return !value->empty();
}

bool parse_vdi_image_type(const std::string& text, std::uint32_t* image_type)
{
    if (image_type == nullptr) {
        return false;
    }
    if (text == "dynamic") {
        *image_type = IMGFMT_VDI_IMAGE_TYPE_DYNAMIC;
        return true;
    }
    if (text == "fixed") {
        *image_type = IMGFMT_VDI_IMAGE_TYPE_FIXED;
        return true;
    }
    return false;
}

bool parse_hex_bytes(const std::string& text, std::vector<std::uint8_t>* bytes, std::string* error)
{
    std::string filtered;

    if (bytes == nullptr) {
        return false;
    }
    for (char ch : text) {
        if (std::isspace(static_cast<unsigned char>(ch))) {
            continue;
        }
        filtered.push_back(ch);
    }
    if ((filtered.size() % 2U) != 0U) {
        if (error != nullptr) {
            *error = "hex string length must be even";
        }
        return false;
    }

    bytes->clear();
    bytes->reserve(filtered.size() / 2U);
    for (std::size_t index = 0; index < filtered.size(); index += 2U) {
        const std::string part = filtered.substr(index, 2U);
        std::size_t consumed = 0;
        unsigned long value = 0;

        try {
            value = std::stoul(part, &consumed, 16);
        } catch (...) {
            if (error != nullptr) {
                *error = "invalid hex byte";
            }
            return false;
        }
        if ((consumed != part.size()) || (value > 0xFFUL)) {
            if (error != nullptr) {
                *error = "invalid hex byte";
            }
            return false;
        }
        bytes->push_back(static_cast<std::uint8_t>(value));
    }
    return true;
}

std::string escape_text_bytes(const std::vector<std::uint8_t>& data)
{
    std::ostringstream stream;

    for (std::uint8_t byte : data) {
        switch (byte) {
            case '\n': stream << "\\n"; break;
            case '\r': stream << "\\r"; break;
            case '\t': stream << "\\t"; break;
            case '\\': stream << "\\\\"; break;
            case '"': stream << "\\\""; break;
            default:
                if ((byte >= 0x20U) && (byte <= 0x7eU)) {
                    stream << static_cast<char>(byte);
                } else {
                    stream << "\\x"
                           << std::hex
                           << std::setw(2)
                           << std::setfill('0')
                           << std::nouppercase
                           << static_cast<unsigned int>(byte)
                           << std::dec;
                }
                break;
        }
    }
    return stream.str();
}

std::string to_hex_string(const std::vector<std::uint8_t>& data)
{
    std::ostringstream stream;

    for (std::size_t index = 0; index < data.size(); ++index) {
        if (index != 0U) {
            stream << ' ';
        }
        stream << std::uppercase
               << std::hex
               << std::setw(2)
               << std::setfill('0')
               << static_cast<unsigned int>(data[index])
               << std::dec;
    }
    return stream.str();
}

std::string uuid_to_text(const std::uint8_t* uuid)
{
    std::ostringstream stream;
    static constexpr int groups[] = {4, 2, 2, 2, 6};
    int group_index = 0;
    int bytes_in_group = 0;

    for (int index = 0; index < 16; ++index) {
        if ((group_index < 5) && (bytes_in_group == groups[group_index])) {
            stream << '-';
            group_index += 1;
            bytes_in_group = 0;
        }
        stream << std::hex
               << std::nouppercase
               << std::setw(2)
               << std::setfill('0')
               << static_cast<unsigned int>(uuid[index]);
        bytes_in_group += 1;
    }
    return stream.str();
}

bool ensure_open_vdi(const TestSession* session, std::string* error)
{
    if (session == nullptr) {
        if (error != nullptr) {
            *error = "invalid session";
        }
        return false;
    }
    if (!session->image_file_opened) {
        if (error != nullptr) {
            *error = "no image is open";
        }
        return false;
    }
    if (session->format != TestFormatKind::Vdi) {
        if (error != nullptr) {
            *error = "current image is not vdi";
        }
        return false;
    }
    return true;
}

bool parse_uuid_flag_token(const std::string& text, std::uint32_t* flags)
{
    if (flags == nullptr) {
        return false;
    }
    if (text == "image") {
        *flags = IMGFMT_VDI_UUID_REGENERATE_IMAGE;
        return true;
    }
    if (text == "modify") {
        *flags = IMGFMT_VDI_UUID_REGENERATE_MODIFY;
        return true;
    }
    if (text == "link") {
        *flags = IMGFMT_VDI_UUID_REGENERATE_LINK;
        return true;
    }
    if (text == "parent") {
        *flags = IMGFMT_VDI_UUID_REGENERATE_PARENT;
        return true;
    }
    if (text == "all") {
        *flags = IMGFMT_VDI_UUID_REGENERATE_ALL;
        return true;
    }
    return false;
}

bool parse_repair_flag_token(const std::string& text, std::uint32_t* flags)
{
    if (flags == nullptr) {
        return false;
    }
    if (text == "image-uuid") {
        *flags = IMGFMT_VDI_REPAIR_IMAGE_UUID_IF_ZERO;
        return true;
    }
    if (text == "modify-uuid") {
        *flags = IMGFMT_VDI_REPAIR_MODIFY_UUID_IF_ZERO;
        return true;
    }
    if (text == "clear-linkage") {
        *flags = IMGFMT_VDI_REPAIR_CLEAR_BASE_LINKAGE;
        return true;
    }
    if (text == "blocks-allocated") {
        *flags = IMGFMT_VDI_REPAIR_BLOCKS_ALLOCATED;
        return true;
    }
    if (text == "fixed-block-map") {
        *flags = IMGFMT_VDI_REPAIR_FIXED_BLOCK_MAP;
        return true;
    }
    if (text == "all-safe") {
        *flags = IMGFMT_VDI_REPAIR_ALL_SAFE;
        return true;
    }
    return false;
}

void print_vdi_info(const imgfmt_vdi_file_info& info)
{
    std::cout
        << "ok"
        << " image_type=" << info.image_type
        << " disk_size=" << info.disk_size_bytes
        << " block_size=" << info.block_size_bytes
        << " block_extra=" << info.block_extra_bytes
        << " blocks=" << info.blocks_in_image
        << " allocated=" << info.blocks_allocated
        << " host_size=" << info.host_size_bytes
        << "\n";
}

void print_vdi_uuids(const imgfmt_vdi_uuid_set& uuids)
{
    std::cout
        << "ok"
        << " image=\"" << uuid_to_text(uuids.image_uuid) << "\""
        << " modify=\"" << uuid_to_text(uuids.modify_uuid) << "\""
        << " link=\"" << uuid_to_text(uuids.link_uuid) << "\""
        << " parent=\"" << uuid_to_text(uuids.parent_uuid) << "\""
        << "\n";
}

void print_vdi_repair_result(const imgfmt_vdi_repair_result& result)
{
    std::cout
        << "ok"
        << " applied_flags=" << result.applied_flags
        << " allocated=" << result.blocks_allocated
        << " host_size=" << result.host_size_bytes
        << "\n";
}

void print_help()
{
    std::cout
        << "commands:\n"
        << "  open <raw|vdi> <path> [size=<bytes>] [type=<dynamic|fixed>] [block=<bytes>] [block_extra=<bytes>]\n"
        << "  close\n"
        << "  text-read <offset> <length>\n"
        << "  text-write <offset> \"<text>\"\n"
        << "  hex-read <offset> <length>\n"
        << "  hex-write <offset> \"<hex bytes>\"\n"
        << "  fill-write <offset> <length> <byte>\n"
        << "  vdi-info\n"
        << "  vdi-uuid-show\n"
        << "  vdi-uuid-zero <image|modify|link|parent|all>...\n"
        << "  vdi-uuid-regen <image|modify|link|parent|all>...\n"
        << "  vdi-check\n"
        << "  vdi-repair <image-uuid|modify-uuid|clear-linkage|blocks-allocated|fixed-block-map|all-safe>...\n"
        << "  vdi-discard <offset> <length>\n"
        << "  vdi-compact\n"
        << "  help\n"
        << "  exit\n";
}

void print_ok_open(const TestSession& session)
{
    std::cout
        << "ok format=" << imgfmt_test_format_string(session.format)
        << " path=\"" << session.path << "\""
        << " size=" << session.image_file.size_bytes
        << "\n";
}

void print_error(img_status status, const std::string& message)
{
    std::cout
        << "err status=" << imgfmt_test_status_string(status)
        << " message=\"" << message << "\"\n";
}

int execute_command(TestSession* session, const std::vector<std::string>& tokens)
{
    const std::string& command = tokens[0];

    if (command == "help") {
        print_help();
        return 0;
    }
    if (command == "exit" || command == "quit") {
        return 1;
    }
    if (command == "open") {
        TestFormatKind format = TestFormatKind::None;
        bool has_create_size = false;
        std::uint64_t create_size_bytes = 0;
        bool has_create_image_type = false;
        std::uint32_t create_image_type = 0;
        bool has_create_block_size = false;
        std::uint32_t create_block_size_bytes = 0;
        bool has_create_block_extra = false;
        std::uint32_t create_block_extra_bytes = 0;
        img_status status;

        if (tokens.size() < 3U) {
            print_error(
                IMG_STATUS_USAGE,
                "usage: open <raw|vdi> <path> [size=<bytes>] [type=<dynamic|fixed>] [block=<bytes>] [block_extra=<bytes>]");
            return 0;
        }
        if (!imgfmt_test_parse_format(tokens[1], &format)) {
            print_error(IMG_STATUS_USAGE, "unsupported format");
            return 0;
        }
        for (std::size_t index = 3U; index < tokens.size(); ++index) {
            std::string key;
            std::string value;
            std::uint64_t parsed_u64 = 0;

            if (!split_key_value(tokens[index], &key, &value)) {
                print_error(IMG_STATUS_USAGE, "optional open parameters must be key=value");
                return 0;
            }
            if (key == "size") {
                if (!parse_u64_text(value, &create_size_bytes)) {
                    print_error(IMG_STATUS_INVALID_ARGUMENT, "invalid create size");
                    return 0;
                }
                has_create_size = true;
                continue;
            }
            if (key == "type") {
                if (!parse_vdi_image_type(value, &create_image_type)) {
                    print_error(IMG_STATUS_INVALID_ARGUMENT, "invalid vdi image type");
                    return 0;
                }
                has_create_image_type = true;
                continue;
            }
            if (key == "block") {
                if (!parse_u64_text(value, &parsed_u64) || (parsed_u64 > 0xFFFFFFFFULL)) {
                    print_error(IMG_STATUS_INVALID_ARGUMENT, "invalid block size");
                    return 0;
                }
                create_block_size_bytes = static_cast<std::uint32_t>(parsed_u64);
                has_create_block_size = true;
                continue;
            }
            if (key == "block_extra") {
                if (!parse_u64_text(value, &parsed_u64) || (parsed_u64 > 0xFFFFFFFFULL)) {
                    print_error(IMG_STATUS_INVALID_ARGUMENT, "invalid block extra size");
                    return 0;
                }
                create_block_extra_bytes = static_cast<std::uint32_t>(parsed_u64);
                has_create_block_extra = true;
                continue;
            }
            print_error(IMG_STATUS_USAGE, "unsupported open option");
            return 0;
        }
        status = imgfmt_test_open_with_create_size(
            session,
            format,
            tokens[2],
            has_create_size,
            create_size_bytes,
            has_create_image_type,
            create_image_type,
            has_create_block_size,
            create_block_size_bytes,
            has_create_block_extra,
            create_block_extra_bytes);
        if (status != IMG_STATUS_OK) {
            print_error(status, "open failed");
            return 0;
        }
        print_ok_open(*session);
        return 0;
    }
    if (command == "close") {
        const img_status status = imgfmt_test_close(session);
        if (status != IMG_STATUS_OK) {
            print_error(status, "close failed");
            return 0;
        }
        std::cout << "ok\n";
        return 0;
    }
    if (command == "text-read" || command == "hex-read") {
        std::uint64_t offset = 0;
        std::size_t length = 0;
        std::vector<std::uint8_t> data;
        img_status status;

        if (tokens.size() != 3U) {
            print_error(IMG_STATUS_USAGE, "usage: <text-read|hex-read> <offset> <length>");
            return 0;
        }
        if (!parse_u64_text(tokens[1], &offset) || !parse_size_text(tokens[2], &length)) {
            print_error(IMG_STATUS_INVALID_ARGUMENT, "invalid offset or length");
            return 0;
        }
        status = imgfmt_test_read(session, offset, length, &data);
        if (status != IMG_STATUS_OK) {
            print_error(status, "read failed");
            return 0;
        }
        if (command == "text-read") {
            std::cout << "ok bytes=" << data.size() << " text=\"" << escape_text_bytes(data) << "\"\n";
        } else {
            std::cout << "ok bytes=" << data.size() << " hex=\"" << to_hex_string(data) << "\"\n";
        }
        return 0;
    }
    if (command == "text-write" || command == "hex-write") {
        std::uint64_t offset = 0;
        std::vector<std::uint8_t> data;
        img_status status;

        if (tokens.size() != 3U) {
            print_error(IMG_STATUS_USAGE, "usage: <text-write|hex-write> <offset> <payload>");
            return 0;
        }
        if (!parse_u64_text(tokens[1], &offset)) {
            print_error(IMG_STATUS_INVALID_ARGUMENT, "invalid offset");
            return 0;
        }

        if (command == "text-write") {
            data.assign(tokens[2].begin(), tokens[2].end());
        } else {
            std::string parse_error;
            if (!parse_hex_bytes(tokens[2], &data, &parse_error)) {
                print_error(IMG_STATUS_INVALID_ARGUMENT, parse_error);
                return 0;
            }
        }

        status = imgfmt_test_write(session, offset, data);
        if (status != IMG_STATUS_OK) {
            print_error(status, "write failed");
            return 0;
        }
        std::cout << "ok bytes=" << data.size() << "\n";
        return 0;
    }
    if (command == "fill-write") {
        std::uint64_t offset = 0;
        std::uint64_t length = 0;
        std::uint64_t value = 0;
        img_status status;

        if (tokens.size() != 4U) {
            print_error(IMG_STATUS_USAGE, "usage: fill-write <offset> <length> <byte>");
            return 0;
        }
        if (!parse_u64_text(tokens[1], &offset) ||
            !parse_u64_text(tokens[2], &length) ||
            !parse_u64_text(tokens[3], &value) ||
            (value > 0xFFU)) {
            print_error(IMG_STATUS_INVALID_ARGUMENT, "invalid fill offset, length, or byte");
            return 0;
        }

        status = imgfmt_test_fill(session, offset, length, static_cast<std::uint8_t>(value));
        if (status != IMG_STATUS_OK) {
            print_error(status, "fill failed");
            return 0;
        }
        std::cout << "ok bytes=" << length << " value=" << value << "\n";
        return 0;
    }
    if (command == "vdi-info") {
        imgfmt_vdi_file_info info{};
        std::string error;
        img_status status;

        if (tokens.size() != 1U) {
            print_error(IMG_STATUS_USAGE, "usage: vdi-info");
            return 0;
        }
        if (!ensure_open_vdi(session, &error)) {
            print_error(IMG_STATUS_USAGE, error);
            return 0;
        }
        status = imgfmt_vdi_file_get_info(&session->image_file, &info);
        if (status != IMG_STATUS_OK) {
            print_error(status, "vdi-info failed");
            return 0;
        }
        print_vdi_info(info);
        return 0;
    }
    if (command == "vdi-uuid-show") {
        imgfmt_vdi_uuid_set uuids{};
        std::string error;
        img_status status;

        if (tokens.size() != 1U) {
            print_error(IMG_STATUS_USAGE, "usage: vdi-uuid-show");
            return 0;
        }
        if (!ensure_open_vdi(session, &error)) {
            print_error(IMG_STATUS_USAGE, error);
            return 0;
        }
        status = imgfmt_vdi_file_get_uuids(&session->image_file, &uuids);
        if (status != IMG_STATUS_OK) {
            print_error(status, "vdi-uuid-show failed");
            return 0;
        }
        print_vdi_uuids(uuids);
        return 0;
    }
    if (command == "vdi-uuid-zero" || command == "vdi-uuid-regen") {
        imgfmt_vdi_uuid_set uuids{};
        std::uint32_t flags = 0;
        std::string error;
        img_status status;

        if (tokens.size() < 2U) {
            print_error(
                IMG_STATUS_USAGE,
                command == "vdi-uuid-zero"
                    ? "usage: vdi-uuid-zero <image|modify|link|parent|all>..."
                    : "usage: vdi-uuid-regen <image|modify|link|parent|all>...");
            return 0;
        }
        if (!ensure_open_vdi(session, &error)) {
            print_error(IMG_STATUS_USAGE, error);
            return 0;
        }

        for (std::size_t index = 1U; index < tokens.size(); ++index) {
            std::uint32_t token_flags = 0;
            if (!parse_uuid_flag_token(tokens[index], &token_flags)) {
                print_error(IMG_STATUS_INVALID_ARGUMENT, "invalid uuid field");
                return 0;
            }
            flags |= token_flags;
        }

        if (command == "vdi-uuid-regen") {
            status = imgfmt_vdi_file_regenerate_uuids(&session->image_file, flags);
            if (status != IMG_STATUS_OK) {
                print_error(status, "vdi-uuid-regen failed");
                return 0;
            }
        } else {
            status = imgfmt_vdi_file_get_uuids(&session->image_file, &uuids);
            if (status != IMG_STATUS_OK) {
                print_error(status, "vdi-uuid-zero failed");
                return 0;
            }
            if ((flags & IMGFMT_VDI_UUID_REGENERATE_IMAGE) != 0U) {
                std::memset(uuids.image_uuid, 0, sizeof(uuids.image_uuid));
            }
            if ((flags & IMGFMT_VDI_UUID_REGENERATE_MODIFY) != 0U) {
                std::memset(uuids.modify_uuid, 0, sizeof(uuids.modify_uuid));
            }
            if ((flags & IMGFMT_VDI_UUID_REGENERATE_LINK) != 0U) {
                std::memset(uuids.link_uuid, 0, sizeof(uuids.link_uuid));
            }
            if ((flags & IMGFMT_VDI_UUID_REGENERATE_PARENT) != 0U) {
                std::memset(uuids.parent_uuid, 0, sizeof(uuids.parent_uuid));
            }
            status = imgfmt_vdi_file_set_uuids(&session->image_file, &uuids);
            if (status != IMG_STATUS_OK) {
                print_error(status, "vdi-uuid-zero failed");
                return 0;
            }
        }

        status = imgfmt_vdi_file_get_uuids(&session->image_file, &uuids);
        if (status != IMG_STATUS_OK) {
            print_error(status, "uuid fetch failed");
            return 0;
        }
        print_vdi_uuids(uuids);
        return 0;
    }
    if (command == "vdi-check" || command == "vdi-repair") {
        imgfmt_vdi_repair_result result{};
        std::uint32_t flags = 0;
        std::string error;
        img_status status;

        if (!ensure_open_vdi(session, &error)) {
            print_error(IMG_STATUS_USAGE, error);
            return 0;
        }
        if (command == "vdi-check") {
            if (tokens.size() != 1U) {
                print_error(IMG_STATUS_USAGE, "usage: vdi-check");
                return 0;
            }
        } else {
            if (tokens.size() < 2U) {
                print_error(
                    IMG_STATUS_USAGE,
                    "usage: vdi-repair <image-uuid|modify-uuid|clear-linkage|blocks-allocated|fixed-block-map|all-safe>...");
                return 0;
            }
            for (std::size_t index = 1U; index < tokens.size(); ++index) {
                std::uint32_t token_flags = 0;
                if (!parse_repair_flag_token(tokens[index], &token_flags)) {
                    print_error(IMG_STATUS_INVALID_ARGUMENT, "invalid repair flag");
                    return 0;
                }
                flags |= token_flags;
            }
        }

        status = imgfmt_vdi_file_check_and_repair(&session->image_file, flags, &result);
        if (status != IMG_STATUS_OK) {
            print_error(status, command == "vdi-check" ? "vdi-check failed" : "vdi-repair failed");
            return 0;
        }
        print_vdi_repair_result(result);
        return 0;
    }
    if (command == "vdi-discard") {
        std::uint64_t offset = 0;
        std::uint64_t length = 0;
        std::string error;
        img_status status;

        if (tokens.size() != 3U) {
            print_error(IMG_STATUS_USAGE, "usage: vdi-discard <offset> <length>");
            return 0;
        }
        if (!ensure_open_vdi(session, &error)) {
            print_error(IMG_STATUS_USAGE, error);
            return 0;
        }
        if (!parse_u64_text(tokens[1], &offset) || !parse_u64_text(tokens[2], &length)) {
            print_error(IMG_STATUS_INVALID_ARGUMENT, "invalid discard offset or length");
            return 0;
        }
        status = imgfmt_vdi_file_discard_range(&session->image_file, offset, length);
        if (status != IMG_STATUS_OK) {
            print_error(status, "vdi-discard failed");
            return 0;
        }
        std::cout << "ok bytes=" << length << "\n";
        return 0;
    }
    if (command == "vdi-compact") {
        std::string error;
        img_status status;

        if (tokens.size() != 1U) {
            print_error(IMG_STATUS_USAGE, "usage: vdi-compact");
            return 0;
        }
        if (!ensure_open_vdi(session, &error)) {
            print_error(IMG_STATUS_USAGE, error);
            return 0;
        }
        status = imgfmt_vdi_file_compact(&session->image_file);
        if (status != IMG_STATUS_OK) {
            print_error(status, "vdi-compact failed");
            return 0;
        }
        std::cout << "ok\n";
        return 0;
    }

    print_error(IMG_STATUS_USAGE, "unknown command");
    return 0;
}

} // namespace

int imgfmt_test_run_shell()
{
    TestSession session{};
    std::string line;

    print_help();
    while (true) {
        std::cout << "imgfmt> " << std::flush;
        if (!std::getline(std::cin, line)) {
            break;
        }
        line = trim(line);
        if (line.empty()) {
            continue;
        }

        std::string error;
        const std::vector<std::string> tokens = tokenize_command_line(line, &error);
        if (!error.empty()) {
            print_error(IMG_STATUS_USAGE, error);
            continue;
        }
        if (tokens.empty()) {
            continue;
        }
        if (execute_command(&session, tokens) != 0) {
            break;
        }
    }

    imgfmt_test_close(&session);
    return 0;
}
