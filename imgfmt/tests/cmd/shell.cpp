#include "shell.h"

#include "session.h"

#include <imgfmt/imgfmt_vdi.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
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
