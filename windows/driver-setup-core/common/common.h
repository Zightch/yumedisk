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
    /* true：安装时创建根设备；false：只入库驱动包（总线子设备由父设备枚举）。 */
    bool createDevice;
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
/* 迁移用：旧根设备实例，仅清理，不安装、不建包。 */
extern const std::array<DeviceSpec, 1> kLegacyDeviceSpecs;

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
std::wstring BytesToHex(const BYTE* data, size_t length);

}  // namespace devtidy
