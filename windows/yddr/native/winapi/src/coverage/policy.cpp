#include "coverage/policy.h"

#include "yddr_winapi.h"

#include <cstring>

namespace yddr::winapi {
namespace {

bool starts_with(const char* value, const char* prefix) noexcept {
    return value != nullptr && prefix != nullptr &&
        _strnicmp(value, prefix, std::strlen(prefix)) == 0;
}

bool is_crt_module(const char* module) noexcept {
    return starts_with(module, "api-ms-win-crt-") || starts_with(module, "vcruntime") ||
        starts_with(module, "msvcp") || _stricmp(module, "ucrtbase.dll") == 0;
}

bool is_ui_shell_or_com_module(const char* module) noexcept {
    return _stricmp(module, "user32.dll") == 0 || _stricmp(module, "gdi32.dll") == 0 ||
        _stricmp(module, "shell32.dll") == 0 || _stricmp(module, "shlwapi.dll") == 0 ||
        _stricmp(module, "shcore.dll") == 0 || _stricmp(module, "ole32.dll") == 0 ||
        _stricmp(module, "oleaut32.dll") == 0 || _stricmp(module, "comctl32.dll") == 0 ||
        _stricmp(module, "dwmapi.dll") == 0 || _stricmp(module, "uxtheme.dll") == 0 ||
        _stricmp(module, "EmbeddedBrowserWebView.dll") == 0;
}

bool is_time_api(const char* name) noexcept {
    return starts_with(name, "QueryPerformance") || starts_with(name, "GetTickCount") ||
        starts_with(name, "GetSystemTime") || starts_with(name, "GetLocalTime") ||
        starts_with(name, "GetSystemTimePrecise");
}

bool is_heap_api(const char* name) noexcept {
    return starts_with(name, "Heap") || starts_with(name, "LocalAlloc") ||
        starts_with(name, "LocalFree");
}

bool is_exception_runtime_api(const char* name) noexcept {
    return _stricmp(name, "RtlPcToFileHeader") == 0 ||
        starts_with(name, "RtlUnwind") ||
        _stricmp(name, "RemoveVectoredExceptionHandler") == 0 ||
        _stricmp(name, "UnhandledExceptionFilter") == 0 ||
        _stricmp(name, "IsDebuggerPresent") == 0 ||
        _stricmp(name, "RaiseException") == 0;
}

bool is_wait_runtime_api(const char* name) noexcept {
    return starts_with(name, "CreateEvent") || starts_with(name, "OpenEvent") ||
        starts_with(name, "CreateMutex") || starts_with(name, "OpenMutex") ||
        starts_with(name, "ReleaseMutex") || starts_with(name, "CreateSemaphore") ||
        starts_with(name, "OpenSemaphore") || starts_with(name, "ReleaseSemaphore") ||
        starts_with(name, "InitializeCriticalSection") ||
        starts_with(name, "EnterCriticalSection") ||
        starts_with(name, "TryEnterCriticalSection") ||
        starts_with(name, "LeaveCriticalSection") ||
        starts_with(name, "DeleteCriticalSection") || starts_with(name, "InitOnce") ||
        starts_with(name, "Interlocked") || starts_with(name, "SleepConditionVariable") ||
        starts_with(name, "WakeConditionVariable") ||
        starts_with(name, "WakeAllConditionVariable") ||
        starts_with(name, "CreateWaitableTimer") || starts_with(name, "SetWaitableTimer");
}

bool is_thread_runtime_api(const char* name) noexcept {
    return starts_with(name, "GetExitCodeThread") || starts_with(name, "Tls") ||
        starts_with(name, "Fls") || starts_with(name, "CreateProcess") ||
        starts_with(name, "GetExitCodeProcess") || starts_with(name, "SwitchToThread") ||
        starts_with(name, "IsThreadAFiber");
}

bool is_memory_runtime_api(const char* name) noexcept {
    return _stricmp(name, "GetProcessHeap") == 0 ||
        _stricmp(name, "EncodePointer") == 0 ||
        _stricmp(name, "DecodePointer") == 0 ||
        _stricmp(name, "IsProcessorFeaturePresent") == 0 ||
        _stricmp(name, "GetSystemInfo") == 0 || starts_with(name, "VirtualQuery");
}

bool is_process_resource_metadata_api(const char* name) noexcept {
    return _stricmp(name, "GetProcessHandleCount") == 0 ||
        _stricmp(name, "GetProcessHeaps") == 0 ||
        _stricmp(name, "GetProcessIoCounters") == 0 ||
        _stricmp(name, "K32GetProcessMemoryInfo") == 0;
}

bool is_module_metadata_api(const char* name) noexcept {
    return _stricmp(name, "K32EnumProcessModules") == 0 ||
        _stricmp(name, "K32GetModuleFileNameExW") == 0 ||
        _stricmp(name, "K32GetModuleInformation") == 0;
}

bool is_thread_metadata_api(const char* name) noexcept {
    return _stricmp(name, "CreateToolhelp32Snapshot") == 0 ||
        _stricmp(name, "Thread32First") == 0 ||
        _stricmp(name, "Thread32Next") == 0;
}

bool is_locale_or_process_setup_api(const char* name) noexcept {
    return starts_with(name, "GetStringType") || starts_with(name, "CompareString") ||
        starts_with(name, "LCMapString") || starts_with(name, "GetCPInfo") ||
        _stricmp(name, "GetOEMCP") == 0 || _stricmp(name, "GetACP") == 0 ||
        starts_with(name, "IsValidCodePage") || starts_with(name, "SetStdHandle") ||
        starts_with(name, "FreeEnvironmentStrings") || starts_with(name, "GetStartupInfo") ||
        starts_with(name, "GetSystemDirectory") || starts_with(name, "GetWindowsDirectory") ||
        starts_with(name, "GetUserProfileDirectory") || starts_with(name, "lstrlen") ||
        starts_with(name, "EnumSystemLocales") || starts_with(name, "GetUserDefaultLCID") ||
        starts_with(name, "GetUserDefaultUILanguage") || starts_with(name, "LCIDToLocaleName") ||
        starts_with(name, "IsValidLocale") || starts_with(name, "GetLocaleInfo") ||
        starts_with(name, "GetTimeFormat") || starts_with(name, "GetDateFormat") ||
        _stricmp(name, "RtlGetVersion") == 0;
}

bool is_file_setup_api(const char* name) noexcept {
    return starts_with(name, "DuplicateHandle") || starts_with(name, "GetFileAttributes") ||
        _stricmp(name, "NtCreateNamedPipeFile") == 0;
}

bool is_module_setup_api(const char* name) noexcept {
    return starts_with(name, "LoadLibrary") || starts_with(name, "LdrLoadDll");
}

bool is_setup_or_metadata_api(const char* name) noexcept {
    return starts_with(name, "GetCurrent") || starts_with(name, "GetModule") ||
        starts_with(name, "GetEnvironment") || starts_with(name, "SetEnvironment") ||
        starts_with(name, "GetCommandLine") || starts_with(name, "GetStdHandle") ||
        starts_with(name, "GetConsole") || starts_with(name, "SetConsole") ||
        starts_with(name, "ReadConsole") || starts_with(name, "WriteConsole") ||
        starts_with(name, "OutputDebug") || starts_with(name, "FormatMessage") ||
        starts_with(name, "MultiByteToWideChar") || starts_with(name, "WideCharToMultiByte") ||
        starts_with(name, "GetFileInformation") || starts_with(name, "SetFileInformation") ||
        starts_with(name, "GetFinalPath") || starts_with(name, "GetFullPath") ||
        starts_with(name, "GetTempPath") || starts_with(name, "FindFirst") ||
        starts_with(name, "FindNext") || starts_with(name, "FindClose") ||
        starts_with(name, "CreateDirectory") || starts_with(name, "DeleteFile") ||
        starts_with(name, "MoveFile") || starts_with(name, "SetFileTime") ||
        starts_with(name, "SetFilePointer") || starts_with(name, "GetFileSize") ||
        starts_with(name, "GetFileType") || starts_with(name, "SetHandleInformation") ||
        starts_with(name, "SetThreadStackGuarantee") || starts_with(name, "Initialize") ||
        starts_with(name, "AcquireSRW") || starts_with(name, "ReleaseSRW") ||
        starts_with(name, "RtlCapture") || starts_with(name, "RtlLookup") ||
        starts_with(name, "RtlVirtual") || starts_with(name, "FlushFileBuffers") ||
        starts_with(name, "FlushInstructionCache");
}

CoveragePolicy excluded(
    YddrWinApiDomain domain,
    YddrWinApiCoverageReason reason) noexcept {
    return {
        static_cast<uint16_t>(YDDR_WINAPI_COVERAGE_EXCLUDED),
        static_cast<uint16_t>(domain),
        static_cast<uint16_t>(reason)};
}

CoveragePolicy unknown(YddrWinApiDomain domain, bool ordinal) noexcept {
    const YddrWinApiCoverageReason reason = ordinal
        ? YDDR_WINAPI_COVERAGE_REASON_UNKNOWN_ORDINAL
        : YDDR_WINAPI_COVERAGE_REASON_UNKNOWN_SIGNATURE;
    return {
        static_cast<uint16_t>(YDDR_WINAPI_COVERAGE_UNKNOWN),
        static_cast<uint16_t>(domain),
        static_cast<uint16_t>(reason)};
}

} // namespace

CoveragePolicy classify_unhooked_api(
    const char* imported_module,
    const char* function_name,
    bool ordinal) noexcept {
    if (imported_module == nullptr || function_name == nullptr) {
        return unknown(YDDR_WINAPI_DOMAIN_UNKNOWN, ordinal);
    }
    if (is_crt_module(imported_module)) {
        return excluded(
            YDDR_WINAPI_DOMAIN_OTHER,
            YDDR_WINAPI_COVERAGE_REASON_CRT_RUNTIME);
    }
    if (is_ui_shell_or_com_module(imported_module)) {
        return excluded(
            YDDR_WINAPI_DOMAIN_OTHER,
            YDDR_WINAPI_COVERAGE_REASON_OUTSIDE_DIAGNOSTIC_SCOPE);
    }
    if (_stricmp(function_name, "SetLastError") == 0) {
        return excluded(
            YDDR_WINAPI_DOMAIN_ERROR,
            YDDR_WINAPI_COVERAGE_REASON_DIAGNOSTIC_INTERNAL);
    }
    if (is_exception_runtime_api(function_name)) {
        return excluded(
            YDDR_WINAPI_DOMAIN_MODULE_EXCEPTION,
            YDDR_WINAPI_COVERAGE_REASON_SETUP_OR_METADATA_ONLY);
    }
    if (is_wait_runtime_api(function_name)) {
        return excluded(
            YDDR_WINAPI_DOMAIN_WAIT_SYNC,
            YDDR_WINAPI_COVERAGE_REASON_HIGH_FREQUENCY_DEFERRED);
    }
    if (is_thread_runtime_api(function_name)) {
        return excluded(
            YDDR_WINAPI_DOMAIN_THREAD_PROCESS,
            YDDR_WINAPI_COVERAGE_REASON_SETUP_OR_METADATA_ONLY);
    }
    if (is_thread_metadata_api(function_name)) {
        return excluded(
            YDDR_WINAPI_DOMAIN_THREAD_PROCESS,
            YDDR_WINAPI_COVERAGE_REASON_SETUP_OR_METADATA_ONLY);
    }
    if (is_process_resource_metadata_api(function_name)) {
        return excluded(
            YDDR_WINAPI_DOMAIN_MEMORY_TIME,
            YDDR_WINAPI_COVERAGE_REASON_SETUP_OR_METADATA_ONLY);
    }
    if (is_module_metadata_api(function_name)) {
        return excluded(
            YDDR_WINAPI_DOMAIN_MODULE_EXCEPTION,
            YDDR_WINAPI_COVERAGE_REASON_SETUP_OR_METADATA_ONLY);
    }
    if (is_memory_runtime_api(function_name)) {
        return excluded(
            YDDR_WINAPI_DOMAIN_MEMORY_TIME,
            YDDR_WINAPI_COVERAGE_REASON_SETUP_OR_METADATA_ONLY);
    }
    if (is_file_setup_api(function_name)) {
        return excluded(
            YDDR_WINAPI_DOMAIN_FILE_DEVICE,
            YDDR_WINAPI_COVERAGE_REASON_SETUP_OR_METADATA_ONLY);
    }
    if (is_module_setup_api(function_name)) {
        return excluded(
            YDDR_WINAPI_DOMAIN_MODULE_EXCEPTION,
            YDDR_WINAPI_COVERAGE_REASON_SETUP_OR_METADATA_ONLY);
    }
    if (is_locale_or_process_setup_api(function_name)) {
        return excluded(
            YDDR_WINAPI_DOMAIN_OTHER,
            YDDR_WINAPI_COVERAGE_REASON_OUTSIDE_DIAGNOSTIC_SCOPE);
    }
    if (_stricmp(imported_module, "ws2_32.dll") == 0 ||
        _stricmp(imported_module, "mswsock.dll") == 0) {
        return excluded(
            YDDR_WINAPI_DOMAIN_NETWORK,
            YDDR_WINAPI_COVERAGE_REASON_SETUP_OR_METADATA_ONLY);
    }
    if (_stricmp(function_name, "ReadFileEx") == 0 ||
        _stricmp(function_name, "WriteFileEx") == 0) {
        return excluded(
            YDDR_WINAPI_DOMAIN_FILE_DEVICE,
            YDDR_WINAPI_COVERAGE_REASON_CALLBACK_TRAMPOLINE_DEFERRED);
    }
    if (is_time_api(function_name)) {
        return excluded(
            YDDR_WINAPI_DOMAIN_MEMORY_TIME,
            YDDR_WINAPI_COVERAGE_REASON_TIME_CALIBRATED_BY_RUNTIME);
    }
    if (is_heap_api(function_name) || _stricmp(function_name, "WaitOnAddress") == 0 ||
        starts_with(function_name, "WakeByAddress")) {
        return excluded(
            is_heap_api(function_name) ? YDDR_WINAPI_DOMAIN_MEMORY_TIME
                                       : YDDR_WINAPI_DOMAIN_WAIT_SYNC,
            YDDR_WINAPI_COVERAGE_REASON_HIGH_FREQUENCY_DEFERRED);
    }
    if (is_setup_or_metadata_api(function_name) ||
        _stricmp(function_name, "CopyFileExW") == 0 ||
        _stricmp(function_name, "SetFileCompletionNotificationModes") == 0 ||
        _stricmp(function_name, "CancelSynchronousIo") == 0 ||
        _stricmp(function_name, "CreatePipe") == 0 ||
        _stricmp(function_name, "CreateNamedPipeW") == 0 ||
        _stricmp(function_name, "ConnectNamedPipe") == 0 ||
        _stricmp(function_name, "DisconnectNamedPipe") == 0 ||
        _stricmp(function_name, "SetNamedPipeHandleState") == 0) {
        return excluded(
            _stricmp(function_name, "CopyFileExW") == 0
                ? YDDR_WINAPI_DOMAIN_FILE_DEVICE
                : YDDR_WINAPI_DOMAIN_OTHER,
            _stricmp(function_name, "CopyFileExW") == 0
                ? YDDR_WINAPI_COVERAGE_REASON_OUTSIDE_DIAGNOSTIC_SCOPE
                : YDDR_WINAPI_COVERAGE_REASON_SETUP_OR_METADATA_ONLY);
    }
    if (_stricmp(imported_module, "bcrypt.dll") == 0 ||
        _stricmp(imported_module, "bcryptprimitives.dll") == 0 ||
        _stricmp(imported_module, "crypt32.dll") == 0 ||
        _stricmp(imported_module, "setupapi.dll") == 0 ||
        _stricmp(imported_module, "advapi32.dll") == 0) {
        return excluded(
            YDDR_WINAPI_DOMAIN_OTHER,
            YDDR_WINAPI_COVERAGE_REASON_OUTSIDE_DIAGNOSTIC_SCOPE);
    }
    return unknown(YDDR_WINAPI_DOMAIN_UNKNOWN, ordinal);
}

} // namespace yddr::winapi
