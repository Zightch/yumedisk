#ifndef YUMEDISK_MKFS_TEST_UTIL_H
#define YUMEDISK_MKFS_TEST_UTIL_H

#include <img/img_instance.h>
#include <img/img_plugin.h>
#include <img/img_status.h>

#include <chrono>
#include <future>
#include <thread>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#if UINTPTR_MAX == UINT64_MAX
static_assert(sizeof(img_instance) == 88U, "img_instance ABI 2 size");
static_assert(offsetof(img_instance, context) == 0U, "img_instance context offset");
static_assert(offsetof(img_instance, io) == 8U, "img_instance io offset");
static_assert(offsetof(img_instance, resize) == 64U, "img_instance resize offset");
static_assert(offsetof(img_instance, image_state) == 72U, "img_instance image_state offset");
static_assert(offsetof(img_instance, close) == 80U, "img_instance close offset");
static_assert(sizeof(byteio) == 56U, "byteio ABI 1 size");
#endif

inline int test_failures = 0;

inline void check(bool condition, const std::string& what)
{
    if (condition) {
        std::cout << "PASS: " << what << '\n';
    } else {
        test_failures += 1;
        std::cout << "FAIL: " << what << '\n';
    }
}

inline int test_report()
{
    if (test_failures != 0) {
        std::cout << test_failures << " checks failed\n";
        return 1;
    }
    std::cout << "all checks passed\n";
    return 0;
}

inline std::string unique_suffix()
{
    static std::uint64_t counter = 0U;
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();

    counter += 1U;
    return std::to_string(now) + "-" + std::to_string(counter);
}

inline std::filesystem::path temp_directory()
{
    std::error_code error;
    const std::filesystem::path directory = std::filesystem::temp_directory_path(error);

    return error ? std::filesystem::path(".") : directory;
}

class TempFile {
public:
    explicit TempFile(const std::string& name, const std::string& extension = "")
    {
        path_ = temp_directory() /
            ("mkfs-test-" + name + "-" + unique_suffix() + extension);
    }

    ~TempFile()
    {
        std::error_code error;

        std::filesystem::remove(path_, error);
        std::filesystem::remove(path_.string() + ".mocklog", error);
        std::filesystem::remove(path_.string() + ".opened", error);
    }

    TempFile(const TempFile&) = delete;
    TempFile& operator=(const TempFile&) = delete;

    const std::filesystem::path& path() const { return path_; }
    std::string text() const { return path_.string(); }

private:
    std::filesystem::path path_;
};

template <class Open>
void check_exclusive_create(Open open)
{
    TempFile file("exclusive");
    const std::string path = file.text();
    std::promise<void> start;
    auto ready = start.get_future().share();
    img_status results[2]{};
    auto create = [&](int i) {
        img_instance io{};
        ready.wait();
        results[i] = open(path, IMG_OPEN_FLAG_MUST_CREATE, 4U * 1024U * 1024U, &io);
        if (results[i] == IMG_STATUS_OK) {
            img_instance_close(&io);
        }
    };
    std::thread first(create, 0);
    std::thread second(create, 1);
    start.set_value();
    first.join();
    second.join();
    check((results[0] == IMG_STATUS_OK && results[1] == IMG_STATUS_ALREADY_EXISTS) ||
          (results[1] == IMG_STATUS_OK && results[0] == IMG_STATUS_ALREADY_EXISTS),
          "exactly one concurrent MUST_CREATE wins");
    img_instance io{};
    check(open(path, IMG_OPEN_FLAG_OPEN_EXISTING, 0U, &io) == IMG_STATUS_OK &&
          io.io.size_bytes == 4U * 1024U * 1024U, "winner image can be reopened");
    img_instance_close(&io);
}

class TempDir {
public:
    explicit TempDir(const std::string& name)
    {
        path_ = temp_directory() / ("mkfs-test-dir-" + name + "-" + unique_suffix());
        std::error_code error;
        std::filesystem::create_directories(path_, error);
    }

    ~TempDir()
    {
        std::error_code error;

        std::filesystem::remove_all(path_, error);
    }

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    const std::filesystem::path& path() const { return path_; }
    std::string text() const { return path_.string(); }

private:
    std::filesystem::path path_;
};

inline int seek64(std::FILE* stream, std::uint64_t offset)
{
#if defined(_WIN32)
    return _fseeki64(stream, static_cast<__int64>(offset), SEEK_SET);
#else
    return fseeko(stream, static_cast<off_t>(offset), SEEK_SET);
#endif
}

inline bool write_file_at(
    const std::string& path,
    std::uint64_t offset,
    const void* data,
    std::size_t length)
{
    std::FILE* stream = std::fopen(path.c_str(), "r+b");

    if (stream == nullptr) {
        return false;
    }
    bool ok = seek64(stream, offset) == 0;
    if (ok && (length != 0U)) {
        ok = std::fwrite(data, 1U, length, stream) == length;
    }
    if (std::fflush(stream) != 0) {
        ok = false;
    }
    std::fclose(stream);
    return ok;
}

inline bool write_file_at(
    const std::string& path,
    std::uint64_t offset,
    const std::vector<std::uint8_t>& data)
{
    return write_file_at(path, offset, data.data(), data.size());
}

inline bool read_file_at(
    const std::string& path,
    std::uint64_t offset,
    void* data,
    std::size_t length)
{
    std::FILE* stream = std::fopen(path.c_str(), "rb");

    if (stream == nullptr) {
        return false;
    }
    bool ok = seek64(stream, offset) == 0;
    if (ok && (length != 0U)) {
        ok = std::fread(data, 1U, length, stream) == length;
    }
    std::fclose(stream);
    return ok;
}

inline bool read_file_at(
    const std::string& path,
    std::uint64_t offset,
    std::vector<std::uint8_t>* data)
{
    if (data == nullptr) {
        return false;
    }
    return read_file_at(path, offset, data->data(), data->size());
}

inline std::uint64_t file_size_of(const std::string& path)
{
    std::error_code error;
    const std::uint64_t size = std::filesystem::file_size(path, error);

    return error ? 0U : size;
}

inline std::string read_text_file(const std::string& path)
{
    std::ifstream stream(path, std::ios::binary);
    std::ostringstream buffer;

    if (!stream) {
        return {};
    }
    buffer << stream.rdbuf();
    return buffer.str();
}

inline bool copy_file_to(const std::string& source, const std::filesystem::path& destination)
{
    std::error_code error;

    std::filesystem::copy_file(
        source,
        destination,
        std::filesystem::copy_options::overwrite_existing,
        error);
    return !error;
}

inline void remove_quiet(const std::filesystem::path& path)
{
    std::error_code error;

    std::filesystem::remove(path, error);
}

inline std::string path_with_suffix(const std::string& path, const std::string& suffix)
{
    return path + suffix;
}

#endif
