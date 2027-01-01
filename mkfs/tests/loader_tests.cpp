#include "test_util.h"

#include "loader.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <string>
#include <vector>

namespace {

std::filesystem::path g_exe_dir;

std::string plugin_filename(const std::string& name)
{
#if defined(_WIN32)
    return "yumedisk-img." + name + ".dll";
#else
    return "yumedisk-img." + name + ".so";
#endif
}

void remove_all_plugins()
{
    std::error_code error;

    for (const auto& entry : std::filesystem::directory_iterator(g_exe_dir, error)) {
        if (error) {
            break;
        }
        const std::string filename = entry.path().filename().string();

        if (filename.rfind("yumedisk-img.", 0U) == 0U) {
            std::error_code remove_error;
            std::filesystem::remove(entry.path(), remove_error);
        }
    }
}

class PluginScope {
public:
    PluginScope() { remove_all_plugins(); }
    ~PluginScope() { remove_all_plugins(); }

    PluginScope(const PluginScope&) = delete;
    PluginScope& operator=(const PluginScope&) = delete;

    std::filesystem::path add(const char* source_path)
    {
        const std::filesystem::path source(source_path);
        const std::filesystem::path destination = g_exe_dir / source.filename();

        check(copy_file_to(source.string(), destination), "copies plugin " + source.filename().string());
        return destination;
    }

    std::filesystem::path add_as(const char* source_path, const std::string& file_name)
    {
        const std::filesystem::path source(source_path);
        const std::filesystem::path destination = g_exe_dir / file_name;

        check(copy_file_to(source.string(), destination), "copies plugin as " + file_name);
        return destination;
    }

    std::filesystem::path add_garbage(const std::string& name)
    {
        const std::filesystem::path destination = g_exe_dir / plugin_filename(name);
        std::ofstream stream(destination, std::ios::binary);

        stream << "this is not a dynamic library";
        stream.close();
        return destination;
    }

    std::filesystem::path add_text_file(const std::string& filename)
    {
        const std::filesystem::path destination = g_exe_dir / filename;
        std::ofstream stream(destination, std::ios::binary);

        stream << "ignored";
        stream.close();
        return destination;
    }
};

img_status explicit_open(
    const char* name,
    const std::string& path,
    std::uint32_t flags,
    std::uint64_t create_size,
    img_instance* io,
    std::string* error,
    img_open_result* result_out = nullptr)
{
    char buffer[1024] = {0};
    img_open_result result{};

    result.struct_size = static_cast<std::uint32_t>(sizeof(result));
    result.image_state = IMG_IMAGE_STATE_UNKNOWN;
    const img_status status = mkfs_open_explicit_format(
        name,
        path.c_str(),
        flags,
        512U,
        create_size,
        io,
        &result,
        buffer,
        sizeof(buffer));

    if (error != nullptr) {
        *error = buffer;
    }
    if (result_out != nullptr) {
        *result_out = result;
    }
    return status;
}

img_status auto_open(
    const std::string& path,
    std::uint32_t flags,
    std::uint64_t create_size,
    img_instance* io,
    std::string* error,
    img_open_result* result_out = nullptr)
{
    char buffer[1024] = {0};
    img_open_result result{};

    result.struct_size = static_cast<std::uint32_t>(sizeof(result));
    result.image_state = IMG_IMAGE_STATE_UNKNOWN;
    const img_status status = mkfs_open_auto_format(
        path.c_str(),
        flags,
        512U,
        create_size,
        io,
        &result,
        buffer,
        sizeof(buffer));

    if (error != nullptr) {
        *error = buffer;
    }
    if (result_out != nullptr) {
        *result_out = result;
    }
    return status;
}

bool contains(const std::string& text, const std::string& part)
{
    return text.find(part) != std::string::npos;
}

void test_format_name_normalize()
{
    char output[128] = {0};

    check(
        (mkfs_format_name_normalize("RAW", output, sizeof(output)) == IMG_STATUS_OK) &&
            (std::strcmp(output, "raw") == 0),
        "format name is lowercased");
    check(
        (mkfs_format_name_normalize("vdi-1_a", output, sizeof(output)) == IMG_STATUS_OK) &&
            (std::strcmp(output, "vdi-1_a") == 0),
        "format name accepts letters, digits, underscore and hyphen");
    check(mkfs_format_name_normalize("", output, sizeof(output)) == IMG_STATUS_INVALID_ARGUMENT, "empty format name is rejected");
    check(mkfs_format_name_normalize("../evil", output, sizeof(output)) == IMG_STATUS_INVALID_ARGUMENT, "path traversal format name is rejected");
    check(mkfs_format_name_normalize("a/b", output, sizeof(output)) == IMG_STATUS_INVALID_ARGUMENT, "slash in format name is rejected");
    check(mkfs_format_name_normalize("a\\b", output, sizeof(output)) == IMG_STATUS_INVALID_ARGUMENT, "backslash in format name is rejected");
    check(mkfs_format_name_normalize("a.b", output, sizeof(output)) == IMG_STATUS_INVALID_ARGUMENT, "dot in format name is rejected");
    check(mkfs_format_name_normalize("-abc", output, sizeof(output)) == IMG_STATUS_INVALID_ARGUMENT, "leading hyphen format name is rejected");
    check(mkfs_format_name_normalize("_abc", output, sizeof(output)) == IMG_STATUS_INVALID_ARGUMENT, "leading underscore format name is rejected");
    check(mkfs_format_name_normalize("a b", output, sizeof(output)) == IMG_STATUS_INVALID_ARGUMENT, "space in format name is rejected");
    {
        std::string long_name(65U, 'a');

        check(mkfs_format_name_normalize(long_name.c_str(), output, sizeof(output)) == IMG_STATUS_INVALID_ARGUMENT, "overlong format name is rejected");
    }
    check(mkfs_format_name_normalize("raw", output, 3U) == IMG_STATUS_INVALID_ARGUMENT, "too small output buffer is rejected");
}

void test_explicit_mock_c()
{
    PluginScope scope;
    const std::filesystem::path plugin = scope.add(MKFS_TEST_PLUGIN_MOCK);
    TempFile file("loader-mock-c", ".mock");
    img_instance io{};
    std::string error;
    std::uint8_t pattern[32];
    std::uint8_t readback[32] = {0};

    for (std::size_t index = 0U; index < sizeof(pattern); ++index) {
        pattern[index] = static_cast<std::uint8_t>(index + 1U);
    }

    check(
        explicit_open("mock", file.text(), IMG_OPEN_FLAG_MUST_CREATE, 8192U, &io, &error) == IMG_STATUS_OK,
        "explicit mock loads C plugin");
    check(io.io.size_bytes == 8192U, "mock C plugin create size");
    check(byteio_write_at(&io.io, 0U, pattern, sizeof(pattern)) == BYTEIO_STATUS_OK, "mock C plugin write");
    check(byteio_read_at(&io.io, 0U, readback, sizeof(readback)) == BYTEIO_STATUS_OK, "mock C plugin read");
    check(std::memcmp(pattern, readback, sizeof(pattern)) == 0, "mock C plugin data round trips");
    check(img_instance_resize(&io, 16384U) == IMG_STATUS_OK, "mock C plugin resize");
    check(io.io.size_bytes == 16384U, "mock C plugin resize updates wrapper size");
    check(
        byteio_read_at(&io.io, 0U, readback, sizeof(readback)) == BYTEIO_STATUS_OK &&
            std::memcmp(pattern, readback, sizeof(pattern)) == 0,
        "resize refreshes replaced io.context and read callback");
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "mock C plugin flush");
    img_instance_close(&io);

    {
        const std::string log = read_text_file(path_with_suffix(file.text(), ".mocklog"));

        check(contains(log, "open"), "mock C plugin logs open");
        check(contains(log, "resize 16384"), "mock C plugin logs resize");
        check(contains(log, "alt-read"), "resized mock uses replaced callback");
        check(contains(log, "flush"), "mock C plugin logs flush");
        check(contains(log, "close"), "mock C plugin logs close");
    }

    check(
        explicit_open("MOCK", file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io, &error) == IMG_STATUS_OK,
        "explicit format name is lowercased for loading");
    check(io.io.size_bytes == 16384U, "mock C plugin reopens existing file");
    img_instance_close(&io);

    check(
        explicit_open("mock", file.text(), IMG_OPEN_FLAG_MUST_CREATE, 8192U, &io, &error) == IMG_STATUS_ALREADY_EXISTS,
        "mock C plugin reports already-exists");
    check(contains(error, "mock"), "already-exists error names plugin");

    {
        std::error_code remove_error;
        std::filesystem::remove(plugin, remove_error);
        check(!remove_error, "plugin module is unloaded after close and failed open");
    }
    remove_quiet(path_with_suffix(file.text(), ".mocklog"));
}

void test_explicit_mock_cpp()
{
    PluginScope scope;
    const std::filesystem::path plugin = scope.add(MKFS_TEST_PLUGIN_MOCKCPP);
    TempFile file("loader-mock-cpp", ".mock");
    TempFile throwing("loader-throwme", ".mock");
    img_instance io{};
    std::string error;

    check(
        explicit_open("mockcpp", file.text(), IMG_OPEN_FLAG_MUST_CREATE, 4096U, &io, &error) == IMG_STATUS_OK,
        "explicit mockcpp loads C++ plugin");
    check(io.io.size_bytes == 4096U, "mockcpp create size");
    check(byteio_write_at(&io.io, 0U, "abc", 3U) == BYTEIO_STATUS_OK, "mockcpp write");
    {
        char readback[3] = {0, 0, 0};

        check(byteio_read_at(&io.io, 0U, readback, sizeof(readback)) == BYTEIO_STATUS_OK, "mockcpp read");
        check(std::memcmp(readback, "abc", 3U) == 0, "mockcpp read matches write");
    }
    check(img_instance_resize(&io, 8192U) == IMG_STATUS_OK, "mockcpp resize");
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "mockcpp flush");
    img_instance_close(&io);
    {
        const std::string log = read_text_file(path_with_suffix(file.text(), ".mocklog"));

        check(contains(log, "resize 8192") && contains(log, "flush") && contains(log, "close"), "mockcpp logs calls");
    }

    check(
        explicit_open("mockcpp", throwing.text(), IMG_OPEN_FLAG_MUST_CREATE, 4096U, &io, &error) == IMG_STATUS_ABORTED,
        "C++ exception is converted to a status at the export boundary");
    check(error.empty() || contains(error, "mockcpp"), "C++ exception error is reported");

    {
        std::error_code remove_error;
        std::filesystem::remove(plugin, remove_error);
        check(!remove_error, "mockcpp module is unloaded after close");
    }
    remove_quiet(path_with_suffix(file.text(), ".mocklog"));
}

void test_plugin_byteio_callbacks()
{
    PluginScope scope;
    scope.add(MKFS_TEST_PLUGIN_RAW);
    scope.add(MKFS_TEST_PLUGIN_VDI);
    scope.add(MKFS_TEST_PLUGIN_VMDK);
    scope.add(MKFS_TEST_PLUGIN_QCOW2);
    for (const std::string format : {"raw", "vdi", "vmdk", "qcow2"}) {
        TempFile file("byteio-" + format, "." + format);
        img_instance instance{};
        std::string error;
        const auto opened = explicit_open(format.c_str(), file.text(), IMG_OPEN_FLAG_MUST_CREATE,
                                          4ULL * 1024ULL * 1024ULL, &instance, &error);
        check(opened == IMG_STATUS_OK, format + " opens for ByteIO tests: " + error);
        if (opened != IMG_STATUS_OK) continue;

        byteio io = instance.io;
        check(io.read_at(&io, io.size_bytes, nullptr, 0) == BYTEIO_STATUS_OK &&
              io.write_at(&io, io.size_bytes, nullptr, 1) == BYTEIO_STATUS_OUT_OF_RANGE &&
              io.read_at(&io, 0, nullptr, 1) == BYTEIO_STATUS_INVALID_ARGUMENT &&
              io.fill_range(&io, 1, UINT64_MAX, 0) == BYTEIO_STATUS_OUT_OF_RANGE,
              format + " callback checks precede I/O");
        byteio detached = io;
        detached.context = nullptr;
        check(detached.flush(&detached) == BYTEIO_STATUS_INVALID_STATE,
              format + " rejects absent instance");

        constexpr size_t length = 131073U;
        std::atomic<bool> ok{true};
        std::thread writer([&] {
            std::vector<uint8_t> data(length, 9);
            for (int i = 0; i < 8; ++i) {
                if (byteio_write_at(&instance.io, 11, data.data(), length) != BYTEIO_STATUS_OK ||
                    byteio_fill_range(&instance.io, 11, length, 7) != BYTEIO_STATUS_OK) ok = false;
            }
        });
        std::vector<uint8_t> data(length);
        for (int i = 0; i < 16; ++i) {
            if (byteio_read_at(&io, 11, data.data(), length) != BYTEIO_STATUS_OK ||
                (data[0] != 0 && data[0] != 7 && data[0] != 9) ||
                !std::all_of(data.begin(), data.end(), [&](uint8_t v) { return v == data[0]; })) ok = false;
        }
        writer.join();
        check(ok && byteio_flush(&io) == BYTEIO_STATUS_OK &&
              byteio_read_at(&io, 11, data.data(), length) == BYTEIO_STATUS_OK &&
              std::all_of(data.begin(), data.end(), [](uint8_t v) { return v == 7; }),
              format + " descriptor copies share complete requests");
        img_instance_close(&instance);
    }
}

void test_auto_extension_matching()
{
    PluginScope scope;
    scope.add(MKFS_TEST_PLUGIN_RAW);
    scope.add(MKFS_TEST_PLUGIN_VDI);
    scope.add(MKFS_TEST_PLUGIN_VMDK);
    scope.add(MKFS_TEST_PLUGIN_QCOW2);
    scope.add(MKFS_TEST_PLUGIN_MOCK);
    TempFile img("auto-img", ".img");
    TempFile vdi("auto-vdi", ".vdi");
    TempFile vmdk("auto-vmdk", ".vmdk");
    TempFile vmdk_upper("auto-vmdk-upper", ".VMDK");
    TempFile qcow2("auto-qcow2", ".qcow2");
    TempFile qcow2_upper("auto-qcow2-upper", ".QCOW2");
    TempFile mock("auto-mock", ".mock");
    TempFile upper_mock("auto-upper", ".MOCK");
    TempFile raw_upper("auto-raw-upper", ".RAW");
    TempFile no_extension("auto-noext-raw", "");
    img_instance io{};
    std::string error;

    check(
        auto_open(img.text(), IMG_OPEN_FLAG_MUST_CREATE, 65536U, &io, &error) == IMG_STATUS_OK,
        "auto selects raw for .img");
    check(io.io.size_bytes == 65536U, "auto raw size");
    img_instance_close(&io);
    check(!std::filesystem::exists(path_with_suffix(img.text(), ".mocklog")), "auto .img does not call mock open");

    check(
        auto_open(no_extension.text(), IMG_OPEN_FLAG_MUST_CREATE, 65536U, &io, &error) == IMG_STATUS_OK,
        "auto selects raw when target path has no suffix");
    check(io.io.size_bytes == 65536U, "auto no-suffix raw size");
    img_instance_close(&io);

    check(
        auto_open(vdi.text(), IMG_OPEN_FLAG_MUST_CREATE, 4ULL * 1024ULL * 1024ULL, &io, &error) == IMG_STATUS_OK,
        "auto selects vdi for .vdi");
    check(io.io.size_bytes == 4ULL * 1024ULL * 1024ULL, "auto vdi size");
    img_instance_close(&io);
    check(file_size_of(vdi.text()) == 2ULL * 1024ULL * 1024ULL, "auto selected VDI plugin creates VDI host file");
    check(!std::filesystem::exists(path_with_suffix(vdi.text(), ".mocklog")), "auto .vdi does not call mock open");

    check(
        auto_open(vmdk.text(), IMG_OPEN_FLAG_MUST_CREATE, 1ULL * 1024ULL * 1024ULL, &io, &error) == IMG_STATUS_OK,
        "auto selects vmdk for .vmdk");
    check(io.io.size_bytes == 1ULL * 1024ULL * 1024ULL, "auto vmdk size");
    img_instance_close(&io);
    check(file_size_of(vmdk.text()) == 64ULL * 1024ULL, "auto selected VMDK plugin creates sparse host file");
    check(!std::filesystem::exists(path_with_suffix(vmdk.text(), ".mocklog")), "auto .vmdk does not call mock open");

    check(
        auto_open(vmdk_upper.text(), IMG_OPEN_FLAG_MUST_CREATE, 1ULL * 1024ULL * 1024ULL, &io, &error) == IMG_STATUS_OK,
        "auto matches .VMDK case-insensitively");
    img_instance_close(&io);

    check(
        auto_open(qcow2.text(), IMG_OPEN_FLAG_MUST_CREATE, 4ULL * 1024ULL * 1024ULL, &io, &error) == IMG_STATUS_OK,
        "auto selects qcow2 for .qcow2");
    check(io.io.size_bytes == 4ULL * 1024ULL * 1024ULL, "auto qcow2 size");
    img_instance_close(&io);
    check(file_size_of(qcow2.text()) == 4ULL * 65536ULL, "auto selected QCOW2 plugin creates QCOW2 host file");
    check(!std::filesystem::exists(path_with_suffix(qcow2.text(), ".mocklog")), "auto .qcow2 does not call mock open");
    check(
        auto_open(qcow2_upper.text(), IMG_OPEN_FLAG_MUST_CREATE, 4ULL * 1024ULL * 1024ULL, &io, &error) == IMG_STATUS_OK,
        "auto matches .QCOW2 case-insensitively");
    img_instance_close(&io);

    check(
        auto_open(mock.text(), IMG_OPEN_FLAG_MUST_CREATE, 8192U, &io, &error) == IMG_STATUS_OK,
        "auto selects mock for .mock");
    check(io.io.size_bytes == 8192U, "auto mock size");
    img_instance_close(&io);
    check(std::filesystem::exists(path_with_suffix(mock.text(), ".mocklog")), "auto .mock calls mock open");

    check(
        auto_open(upper_mock.text(), IMG_OPEN_FLAG_MUST_CREATE, 8192U, &io, &error) == IMG_STATUS_OK,
        "auto matches extension case-insensitively");
    img_instance_close(&io);

    check(
        auto_open(raw_upper.text(), IMG_OPEN_FLAG_MUST_CREATE, 65536U, &io, &error) == IMG_STATUS_OK,
        "auto matches .RAW to raw plugin");
    img_instance_close(&io);

    check(
        explicit_open("mock", mock.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io, &error) == IMG_STATUS_OK,
        "explicit mock works alongside other plugins");
    img_instance_close(&io);

    check(
        explicit_open("raw", img.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io, &error) == IMG_STATUS_OK,
        "explicit raw works alongside other plugins");
    img_instance_close(&io);
}

void test_auto_failures()
{
    {
        PluginScope scope;
        TempFile file("auto-empty", ".img");
        img_instance io{};
        std::string error;

        check(
            auto_open(file.text(), IMG_OPEN_FLAG_MUST_CREATE, 4096U, &io, &error) == IMG_STATUS_PLUGIN_NO_MATCH,
            "auto with no plugins reports no match");
        check(contains(error, "--format"), "auto no-match message suggests --format");
        check(
            explicit_open("raw", file.text(), IMG_OPEN_FLAG_MUST_CREATE, 4096U, &io, &error) ==
                IMG_STATUS_PLUGIN_NOT_FOUND,
            "explicit missing plugin reports plugin-not-found");
        check(contains(error, plugin_filename("raw")), "missing plugin error names plugin file");
    }

    {
        PluginScope scope;
        scope.add(MKFS_TEST_PLUGIN_MOCK);
        TempFile no_extension("auto-noext", "");
        TempFile unknown("auto-unknown", ".xyz");
        TempFile dot_dir("auto-dotdir", ".dir");
        img_instance io{};
        std::string error;

        check(
            auto_open(no_extension.text(), IMG_OPEN_FLAG_MUST_CREATE, 4096U, &io, &error) ==
                IMG_STATUS_PLUGIN_NO_MATCH,
            "auto rejects path without extension");
        check(contains(error, "--format"), "no-extension error suggests --format");
        check(
            auto_open(unknown.text(), IMG_OPEN_FLAG_MUST_CREATE, 4096U, &io, &error) ==
                IMG_STATUS_PLUGIN_NO_MATCH,
            "auto rejects unknown extension");
        check(contains(error, ".xyz"), "unknown extension error names extension");
        check(contains(error, "--format"), "unknown extension error suggests --format");
        (void)dot_dir;
    }

    {
        PluginScope scope;
        scope.add(MKFS_TEST_PLUGIN_MOCK);
        scope.add(MKFS_TEST_PLUGIN_MOCKCPP);
        TempFile file("auto-conflict", ".mock");
        img_instance io{};
        std::string error;

        check(
            auto_open(file.text(), IMG_OPEN_FLAG_MUST_CREATE, 4096U, &io, &error) ==
                IMG_STATUS_PLUGIN_EXTENSION_CONFLICT,
            "auto reports extension conflict");
        check(contains(error, ".mock"), "conflict error names extension");
        check(contains(error, "mock") && contains(error, "mockcpp"), "conflict error names both plugins");
        check(!std::filesystem::exists(path_with_suffix(file.text(), ".mocklog")), "conflict does not call any plugin open");
        check(!std::filesystem::exists(file.text()), "conflict does not create the image file");
    }

    {
        PluginScope scope;
        scope.add(MKFS_TEST_PLUGIN_MOCK);
        scope.add(MKFS_TEST_PLUGIN_BADABI);
        TempFile file("auto-badabi", ".mock");
        img_instance io{};
        std::string error;

        check(
            auto_open(file.text(), IMG_OPEN_FLAG_MUST_CREATE, 4096U, &io, &error) ==
                IMG_STATUS_PLUGIN_ABI_VERSION_MISMATCH,
            "auto fails on candidate with old ABI");
        check(contains(error, plugin_filename("badabi")), "ABI mismatch error names plugin");
        check(contains(error, "ABI version 1, expected 2"), "released ABI 1 is rejected before open");
        check(!std::filesystem::exists(path_with_suffix(file.text(), ".opened")), "ABI mismatch does not call plugin open");
        check(!std::filesystem::exists(path_with_suffix(file.text(), ".mocklog")), "ABI mismatch does not call good plugin open");
        check(
            explicit_open("mock", file.text(), IMG_OPEN_FLAG_MUST_CREATE, 4096U, &io, &error) == IMG_STATUS_OK,
            "explicit mock ignores other invalid plugins");
        img_instance_close(&io);
    }

    {
        PluginScope scope;
        scope.add(MKFS_TEST_PLUGIN_MOCK);
        scope.add(MKFS_TEST_PLUGIN_BADSIZE);
        TempFile file("auto-badsize", ".mock");
        img_instance io{};
        std::string error;

        check(
            auto_open(file.text(), IMG_OPEN_FLAG_MUST_CREATE, 4096U, &io, &error) ==
                IMG_STATUS_PLUGIN_STRUCT_SIZE_MISMATCH,
            "auto fails on candidate with wrong struct size");
        check(!std::filesystem::exists(path_with_suffix(file.text(), ".opened")), "struct size mismatch does not call plugin open");
    }

    {
        PluginScope scope;
        scope.add(MKFS_TEST_PLUGIN_MOCK);
        scope.add(MKFS_TEST_PLUGIN_BADENTRY);
        TempFile file("auto-badentry", ".mock");
        img_instance io{};
        std::string error;

        check(
            auto_open(file.text(), IMG_OPEN_FLAG_MUST_CREATE, 4096U, &io, &error) ==
                IMG_STATUS_PLUGIN_ENTRY_MISSING,
            "auto fails on candidate without entry");
        check(contains(error, plugin_filename("badentry")), "missing entry error names plugin");
    }

    {
        PluginScope scope;
        scope.add(MKFS_TEST_PLUGIN_MOCK);
        scope.add(MKFS_TEST_PLUGIN_BADEXT);
        TempFile file("auto-badext", ".mock");
        img_instance io{};
        std::string error;

        check(
            auto_open(file.text(), IMG_OPEN_FLAG_MUST_CREATE, 4096U, &io, &error) ==
                IMG_STATUS_PLUGIN_EXTENSION_INVALID,
            "auto fails on candidate with invalid extension declaration");
        check(!std::filesystem::exists(path_with_suffix(file.text(), ".opened")), "invalid extension does not call plugin open");
    }

    {
        PluginScope scope;
        scope.add(MKFS_TEST_PLUGIN_MOCK);
        scope.add_garbage("badlib");
        TempFile file("auto-badlib", ".mock");
        img_instance io{};
        std::string error;

        check(
            auto_open(file.text(), IMG_OPEN_FLAG_MUST_CREATE, 4096U, &io, &error) ==
                IMG_STATUS_PLUGIN_LOAD_FAILED,
            "auto fails on invalid dynamic library");
        check(contains(error, plugin_filename("badlib")), "load failure error names plugin");
        check(
            explicit_open("badlib", file.text(), IMG_OPEN_FLAG_MUST_CREATE, 4096U, &io, &error) ==
                IMG_STATUS_PLUGIN_LOAD_FAILED,
            "explicit load failure is classified");
    }
}

void test_auto_ignores_nonconforming_files()
{
    PluginScope scope;
    scope.add(MKFS_TEST_PLUGIN_MOCK);
    scope.add_text_file(plugin_filename("Bad"));
    scope.add_text_file("other.dll");
    scope.add_text_file("other.so");
    scope.add_text_file("yumedisk-img.dll");
    scope.add_text_file("yumedisk-img.bad.name.dll");
    scope.add_text_file("yumedisk-img.bad name.dll");
    TempFile file("auto-ignore", ".mock");
    img_instance io{};
    std::string error;

    check(
        auto_open(file.text(), IMG_OPEN_FLAG_MUST_CREATE, 4096U, &io, &error) == IMG_STATUS_OK,
        "auto ignores non-conforming files");
    img_instance_close(&io);
}

void test_reserved_auto_plugin_is_skipped()
{
    const std::string plugin_suffix =
#if defined(_WIN32)
        ".dll";
#else
        ".so";
#endif
    const std::string variants[] = { "auto", "AUTO", "AuTo", "aUtO" };

    for (const std::string& variant : variants) {
        PluginScope scope;
        scope.add_as(MKFS_TEST_PLUGIN_MOCK, "yumedisk-img." + variant + plugin_suffix);
        TempFile file("reserved-auto", ".mock");
        img_instance io{};
        std::string error;

        check(
            auto_open(file.text(), IMG_OPEN_FLAG_MUST_CREATE, 4096U, &io, &error) == IMG_STATUS_PLUGIN_NO_MATCH,
            "auto ignores reserved auto plugin " + variant);
        check(contains(error, "--format"), "auto reserved skip suggests explicit format for " + variant);
        check(!std::filesystem::exists(path_with_suffix(file.text(), ".mocklog")), "reserved auto plugin is not opened");
        check(!std::filesystem::exists(path_with_suffix(file.text(), ".opened")), "reserved auto plugin leaves no marker");
        check(!std::filesystem::exists(file.text()), "reserved auto plugin does not create image");

        check(
            explicit_open("auto", file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io, &error) == IMG_STATUS_INVALID_ARGUMENT,
            "explicit auto is rejected for " + variant);
        check(contains(error, "auto"), "explicit auto error mentions reserved name for " + variant);
        check(
            explicit_open("AUTO", file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io, &error) == IMG_STATUS_INVALID_ARGUMENT,
            "explicit AUTO is rejected for " + variant);
        check(!std::filesystem::exists(path_with_suffix(file.text(), ".mocklog")), "explicit auto plugin is not opened");

        FILE* list_stream = tmpfile();
        if (list_stream != nullptr) {
            char list_error[256] = {0};
            const img_status list_status = mkfs_list_plugins(list_stream, list_error, sizeof(list_error));

            check(list_status == IMG_STATUS_OK, "list plugins succeeds with reserved auto plugin " + variant);
            rewind(list_stream);
            std::string listed;
            char buffer[256];
            size_t count;
            while ((count = fread(buffer, 1U, sizeof(buffer), list_stream)) > 0U) {
                listed.append(buffer, count);
            }
            fclose(list_stream);
            check(contains(listed, "(no plugins found)"), "reserved auto plugin is not listed for " + variant);
        }
    }

    {
        PluginScope scope;
        scope.add(MKFS_TEST_PLUGIN_MOCK);
        scope.add_as(MKFS_TEST_PLUGIN_MOCK, "yumedisk-img.AUTO" + plugin_suffix);
        TempFile file("reserved-auto-alongside", ".mock");
        img_instance io{};
        std::string error;

        check(
            auto_open(file.text(), IMG_OPEN_FLAG_MUST_CREATE, 4096U, &io, &error) == IMG_STATUS_OK,
            "reserved auto plugin does not disturb a valid plugin");
        img_instance_close(&io);
    }
}

void test_plugin_without_extensions_is_explicit_only()
{
    PluginScope scope;
    scope.add(MKFS_TEST_PLUGIN_MOCK);
    scope.add(MKFS_TEST_PLUGIN_NOEXT);
    TempFile explicit_file("loader-noext-explicit", ".mock");
    TempFile auto_file("loader-noext-auto", ".noext");
    img_instance io{};
    std::string error;

    check(
        explicit_open("noext", explicit_file.text(), IMG_OPEN_FLAG_MUST_CREATE, 4096U, &io, &error) == IMG_STATUS_OK,
        "plugin with zero extensions loads explicitly");
    check(io.io.size_bytes == 4096U, "explicit-only plugin create size");
    img_instance_close(&io);

    check(
        auto_open(explicit_file.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io, &error) == IMG_STATUS_OK,
        "auto still selects mock when another plugin declares no extensions");
    img_instance_close(&io);

    check(
        auto_open(auto_file.text(), IMG_OPEN_FLAG_MUST_CREATE, 4096U, &io, &error) == IMG_STATUS_PLUGIN_NO_MATCH,
        "plugin with zero extensions does not participate in auto");
}

void test_module_lifetime_with_two_handles()
{
    PluginScope scope;
    const std::filesystem::path plugin = scope.add(MKFS_TEST_PLUGIN_MOCK);
    TempFile first("loader-handle-one", ".mock");
    TempFile second("loader-handle-two", ".mock");
    img_instance io_one{};
    img_instance io_two{};
    std::string error;

    check(
        explicit_open("mock", first.text(), IMG_OPEN_FLAG_MUST_CREATE, 4096U, &io_one, &error) == IMG_STATUS_OK,
        "first mock handle opens");
    check(
        explicit_open("mock", second.text(), IMG_OPEN_FLAG_MUST_CREATE, 4096U, &io_two, &error) == IMG_STATUS_OK,
        "second mock handle opens");
    img_instance_close(&io_one);
    check(byteio_write_at(&io_two.io, 0U, "x", 1U) == BYTEIO_STATUS_OK, "second handle remains usable after first closes");
    img_instance_close(&io_two);
    {
        std::error_code remove_error;
        std::filesystem::remove(plugin, remove_error);
        check(!remove_error, "module unloads after the last handle closes");
    }
}

void test_explicit_invalid_names()
{
    TempFile file("loader-invalid-name", ".mock");
    img_instance io{};
    std::string error;
    std::string long_name(65U, 'a');

    check(
        explicit_open("../evil", file.text(), IMG_OPEN_FLAG_MUST_CREATE, 4096U, &io, &error) ==
            IMG_STATUS_INVALID_ARGUMENT,
        "explicit rejects path traversal name");
    check(
        explicit_open("a/b", file.text(), IMG_OPEN_FLAG_MUST_CREATE, 4096U, &io, &error) ==
            IMG_STATUS_INVALID_ARGUMENT,
        "explicit rejects slash name");
    check(
        explicit_open("a\\b", file.text(), IMG_OPEN_FLAG_MUST_CREATE, 4096U, &io, &error) ==
            IMG_STATUS_INVALID_ARGUMENT,
        "explicit rejects backslash name");
    check(
        explicit_open("a.b", file.text(), IMG_OPEN_FLAG_MUST_CREATE, 4096U, &io, &error) ==
            IMG_STATUS_INVALID_ARGUMENT,
        "explicit rejects dotted name");
    check(
        explicit_open("", file.text(), IMG_OPEN_FLAG_MUST_CREATE, 4096U, &io, &error) ==
            IMG_STATUS_INVALID_ARGUMENT,
        "explicit rejects empty name");
    check(
        explicit_open(long_name.c_str(), file.text(), IMG_OPEN_FLAG_MUST_CREATE, 4096U, &io, &error) ==
            IMG_STATUS_INVALID_ARGUMENT,
        "explicit rejects overlong name");
}

void test_segmented_plugin()
{
    PluginScope scope;
    scope.add(MKFS_TEST_PLUGIN_SEGMENTED);
    TempDir dir("segmented");
    const std::filesystem::path main_path = dir.path() / "disk.seg";
    const std::filesystem::path parent_path = dir.path() / "disk.seg.parent";
    const std::filesystem::path part0_path = dir.path() / "disk.seg.part0";
    const std::filesystem::path part1_path = dir.path() / "disk.seg.part1";
    img_instance io{};
    std::string error;
    std::vector<std::uint8_t> parent_data(8192U, 0xAAU);
    std::vector<std::uint8_t> part0_data(4096U, 0x11U);
    std::vector<std::uint8_t> part1_data(4096U, 0x22U);
    std::vector<std::uint8_t> readback(8192U, 0U);

    {
        std::ofstream main_stream(main_path, std::ios::binary);
        std::ofstream parent_stream(parent_path, std::ios::binary);
        std::ofstream part0_stream(part0_path, std::ios::binary);
        std::ofstream part1_stream(part1_path, std::ios::binary);

        parent_stream.write(reinterpret_cast<const char*>(parent_data.data()), static_cast<std::streamsize>(parent_data.size()));
        part0_stream.write(reinterpret_cast<const char*>(part0_data.data()), static_cast<std::streamsize>(part0_data.size()));
        part1_stream.write(reinterpret_cast<const char*>(part1_data.data()), static_cast<std::streamsize>(part1_data.size()));
    }

    check(
        auto_open(main_path.string(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io, &error) == IMG_STATUS_OK,
        "auto selects segmented plugin for .seg");
    check(io.io.size_bytes == 8192U, "segmented logical size comes from parent");
    check(byteio_read_at(&io.io, 0U, readback.data(), 4096U) == BYTEIO_STATUS_OK, "segmented read part 0");
    check(std::all_of(readback.begin(), readback.begin() + 4096, [](std::uint8_t b) { return b == 0x11U; }), "segmented part 0 content");
    check(byteio_read_at(&io.io, 4096U, readback.data(), 4096U) == BYTEIO_STATUS_OK, "segmented read part 1");
    check(std::all_of(readback.begin(), readback.begin() + 4096, [](std::uint8_t b) { return b == 0x22U; }), "segmented part 1 content");

    {
        std::uint8_t byte = 0x5AU;

        check(byteio_write_at(&io.io, 100U, &byte, 1U) == BYTEIO_STATUS_OK, "segmented write part 0");
        check(byteio_write_at(&io.io, 4096U + 100U, &byte, 1U) == BYTEIO_STATUS_OK, "segmented write part 1");
    }
    check(img_instance_resize(&io, 4096U) == IMG_STATUS_UNSUPPORTED, "segmented resize is unsupported");
    check(byteio_flush(&io.io) == BYTEIO_STATUS_OK, "segmented flush");
    img_instance_close(&io);

    {
        std::vector<std::uint8_t> parent_after(parent_data.size(), 0U);
        std::vector<std::uint8_t> part0_after(part0_data.size(), 0U);
        std::vector<std::uint8_t> part1_after(part1_data.size(), 0U);

        check(read_file_at(parent_path.string(), 0U, parent_after.data(), parent_after.size()), "segmented reads parent after write");
        check(parent_after == parent_data, "segmented writes do not change parent");
        check(read_file_at(part0_path.string(), 0U, part0_after.data(), part0_after.size()), "segmented reads part 0 after write");
        check(read_file_at(part1_path.string(), 0U, part1_after.data(), part1_after.size()), "segmented reads part 1 after write");
        check(part0_after[100] == 0x5AU, "segmented write lands in part 0");
        check(part1_after[100] == 0x5AU, "segmented write lands in part 1");
    }

    check(
        explicit_open("segmented", main_path.string(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io, &error) == IMG_STATUS_OK,
        "segmented explicit open succeeds");
    img_instance_close(&io);

    std::filesystem::remove(part1_path);
    check(
        explicit_open("segmented", main_path.string(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io, &error) ==
            IMG_STATUS_NOT_FOUND,
        "segmented reports missing segment");
    {
        std::error_code remove_error;
        std::filesystem::remove(part0_path, remove_error);
        check(!remove_error, "missing segment failure leaves no open handle");
    }

    std::filesystem::remove(parent_path);
    check(
        explicit_open("segmented", main_path.string(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io, &error) ==
            IMG_STATUS_NOT_FOUND,
        "segmented reports missing parent");
}

void test_open_result_contract()
{
    PluginScope scope;
    scope.add(MKFS_TEST_PLUGIN_MOCK);
    scope.add(MKFS_TEST_PLUGIN_RAW);
    TempFile mock("loader-result-mock", ".mock");
    TempFile raw("loader-result-raw", ".img");
    TempFile missing_raw("loader-result-missing", ".img");
    TempFile rejected_raw("loader-result-rejected", ".img");
    img_instance io{};
    img_open_result result{};
    std::string error;

    check(
        explicit_open(
            "mock",
            mock.text(),
            IMG_OPEN_FLAG_MUST_CREATE,
            4096U,
            &io,
            &error,
            &result) == IMG_STATUS_OK &&
            result.struct_size == static_cast<std::uint32_t>(sizeof(result)) &&
            result.image_state == IMG_IMAGE_STATE_CLEAN,
        "loader propagates clean mock result");
    img_instance_close(&io);
    check(
        auto_open(
            raw.text(),
            IMG_OPEN_FLAG_MUST_CREATE,
            4096U,
            &io,
            &error,
            &result) == IMG_STATUS_OK &&
            result.image_state == IMG_IMAGE_STATE_CLEAN,
        "loader auto open propagates clean raw result");
    img_instance_close(&io);
    check(
        explicit_open(
            "raw",
            raw.text(),
            IMG_OPEN_FLAG_OPEN_EXISTING | IMG_OPEN_FLAG_SAFE_REPAIR,
            0U,
            &io,
            &error,
            &result) == IMG_STATUS_OK &&
            result.image_state == IMG_IMAGE_STATE_CLEAN,
        "loader propagates clean SAFE_REPAIR result");
    img_instance_close(&io);
    check(
        explicit_open(
            "raw",
            missing_raw.text(),
            IMG_OPEN_FLAG_OPEN_EXISTING,
            0U,
            &io,
            &error,
            &result) == IMG_STATUS_NOT_FOUND &&
            result.image_state == IMG_IMAGE_STATE_UNKNOWN,
        "loader propagates unknown missing-file result");
    check(
        explicit_open(
            "raw",
            rejected_raw.text(),
            IMG_OPEN_FLAG_MUST_CREATE | IMG_OPEN_FLAG_SAFE_REPAIR,
            4096U,
            &io,
            &error,
            &result) == IMG_STATUS_UNSUPPORTED &&
            result.image_state == IMG_IMAGE_STATE_UNKNOWN,
        "loader propagates unsupported MUST_CREATE SAFE_REPAIR result");
    check(!std::filesystem::exists(rejected_raw.path()),
        "loader MUST_CREATE SAFE_REPAIR creates no file");
    check(
        explicit_open("missing-plugin", raw.text(), IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io, &error, &result) ==
                IMG_STATUS_PLUGIN_NOT_FOUND &&
            result.struct_size == static_cast<std::uint32_t>(sizeof(result)) &&
            result.image_state == IMG_IMAGE_STATE_UNKNOWN,
        "loader initializes result before plugin lookup failure");

    {
        char buffer[256] = {0};
        img_instance null_io{};

        check(
            mkfs_open_explicit_format(
                "raw",
                raw.text().c_str(),
                IMG_OPEN_FLAG_OPEN_EXISTING,
                512U,
                0U,
                &null_io,
                nullptr,
                buffer,
                sizeof(buffer)) == IMG_STATUS_INVALID_ARGUMENT,
            "loader explicit open rejects null result");
        check(
            mkfs_open_auto_format(
                raw.text().c_str(),
                IMG_OPEN_FLAG_OPEN_EXISTING,
                512U,
                0U,
                &null_io,
                nullptr,
                buffer,
                sizeof(buffer)) == IMG_STATUS_INVALID_ARGUMENT,
            "loader auto open rejects null result");
    }
}

} // namespace

int main(int argc, char** argv)
{
    if (argc > 0) {
        std::error_code error;
        std::filesystem::path executable = std::filesystem::absolute(argv[0], error);

        g_exe_dir = executable.parent_path();
    }
    if (g_exe_dir.empty()) {
        g_exe_dir = std::filesystem::current_path();
    }

    test_format_name_normalize();
    test_explicit_mock_c();
    test_explicit_mock_cpp();
    test_auto_extension_matching();
    test_plugin_byteio_callbacks();
    test_auto_failures();
    test_auto_ignores_nonconforming_files();
    test_reserved_auto_plugin_is_skipped();
    test_plugin_without_extensions_is_explicit_only();
    test_module_lifetime_with_two_handles();
    test_explicit_invalid_names();
    test_segmented_plugin();
    test_open_result_contract();
    {
        img_instance incomplete{};
        check(!img_instance_is_complete(&incomplete), "empty img_instance is incomplete");
        check(!img_instance_is_complete(nullptr), "null img_instance is incomplete");
    }
    remove_all_plugins();
    return test_report();
}
