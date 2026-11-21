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
    const wchar_t* packageDirName;
};

struct DeviceInstance {
    std::wstring instanceId;
    ULONG status;
    ULONG problem;
    bool hasStatus;
};

struct CertificateSpec {
    fs::path path;
    std::vector<BYTE> encoded;
    std::wstring subject;
    std::wstring thumbprint;
};

enum class CertificateMode {
    SelfSigned,
    Release
};

enum class RunMode {
    Install,
    Uninstall,
    Purge
};

extern const std::array<DeviceSpec, 2> kDeviceSpecs;

std::string WideToUtf8(const std::wstring& value);
std::string WideToUtf8(const wchar_t* value);

void LogInfo(const std::wstring& message);
void LogError(const std::wstring& message);
void LogInfoDevice(const wchar_t* device, const std::wstring& message);
void LogErrorDevice(const wchar_t* device, const std::wstring& message);

std::wstring GetLastErrorMessage(DWORD error);
fs::path GetPackageRootFromExecutable();
bool EqualInsensitive(const std::wstring& left, const std::wstring& right);
bool MultiSzContains(const std::vector<wchar_t>& buffer, const std::wstring& value);
std::wstring BytesToHex(const BYTE* data, size_t length);

}  // namespace devtidy
