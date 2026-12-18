#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <Windows.h>

#include <array>
#include <filesystem>
#include <string>
#include <vector>

namespace devtidy {

namespace fs = std::filesystem;

struct DeviceSpec {
    const wchar_t* name;
    const wchar_t* hardwareId;
    const wchar_t* className;
    const GUID* classGuid;
    bool busChild = false;
};

struct DriverPackageSpec {
    const wchar_t* name;
    const wchar_t* infFileName;
    const wchar_t* catalogFileName;
    const DeviceSpec* root;
    bool optional;

    std::vector<fs::path> files() const;
};

struct DeviceInstance {
    std::wstring instanceId;
    ULONG status;
    ULONG problem;
    bool hasStatus;
};

struct CertificateSpec {
    std::vector<BYTE> encoded;
    std::vector<BYTE> hash;
};

enum class RunMode {
    Install,
    Uninstall,
    Purge
};

extern const DeviceSpec kKmdfDevice;
extern const std::array<DeviceSpec, 4> kCleanupDevices;
extern const std::array<DriverPackageSpec, 3> kDriverPackages;

std::string WideToUtf8(const std::wstring& value);
std::string WideToUtf8(const wchar_t* value);

// 默认 ANSI 代码页（CP_ACP）的窄字符串转宽字符；空串或转换失败时返回空串。
std::wstring AnsiToWide(const std::string& value);

void LogInfo(const std::wstring& message);
void LogError(const std::wstring& message);
void LogInfoDevice(const wchar_t* device, const std::wstring& message);
void LogErrorDevice(const wchar_t* device, const std::wstring& message);

std::wstring GetLastErrorMessage(DWORD error);
fs::path GetPackageRootFromExecutable();
bool EqualInsensitive(const std::wstring& left, const std::wstring& right);
bool MultiSzContains(const std::vector<wchar_t>& buffer, const std::wstring& value);

}  // namespace devtidy
