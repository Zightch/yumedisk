#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <tlhelp32.h>

#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

namespace {

constexpr wchar_t kDiagnosticDirectoryVariable[] = L"YUMEDISK_WINAPI_DIAGNOSTIC_DIR";
constexpr wchar_t kReadyEventVariable[] = L"YUMEDISK_WINAPI_DIAGNOSTIC_READY_EVENT";
constexpr wchar_t kFailedEventVariable[] = L"YUMEDISK_WINAPI_DIAGNOSTIC_FAILED_EVENT";
constexpr wchar_t kDiagnosticDllVariable[] = L"YUMEDISK_WINAPI_DIAGNOSTIC_DLL";
constexpr DWORD kInjectionTimeoutMilliseconds = 15000;

std::wstring format_windows_error(DWORD error) {
    wchar_t* buffer = nullptr;
    DWORD length = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
            FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr,
        error,
        MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPWSTR>(&buffer),
        0,
        nullptr);
    std::wstring message;
    if (length != 0 && buffer != nullptr) {
        message.assign(buffer, length);
        while (!message.empty() &&
               (message.back() == L'\r' || message.back() == L'\n' || message.back() == L' ')) {
            message.pop_back();
        }
    }
    if (buffer != nullptr) {
        LocalFree(buffer);
    }
    if (message.empty()) {
        message = L"unknown Windows error";
    }
    return message;
}

int report_error(const std::wstring& operation, DWORD error = GetLastError()) {
    std::wcerr << L"yumedisk diagnostic launcher: " << operation << L" failed: "
               << error << L" (" << format_windows_error(error) << L")\n";
    return 1;
}

std::wstring read_environment(const wchar_t* name) {
    DWORD required = GetEnvironmentVariableW(name, nullptr, 0);
    if (required == 0) {
        return {};
    }
    std::wstring value(required, L'\0');
    DWORD length = GetEnvironmentVariableW(name, value.data(), required);
    if (length == 0) {
        return {};
    }
    value.resize(length);
    return value;
}

class EnvironmentOverride {
public:
    EnvironmentOverride(const wchar_t* name, const std::wstring& value)
        : name_(name) {
        SetLastError(ERROR_SUCCESS);
        DWORD required = GetEnvironmentVariableW(name_.c_str(), nullptr, 0);
        DWORD error = GetLastError();
        existed_ = required != 0 || error != ERROR_ENVVAR_NOT_FOUND;
        if (existed_ && required != 0) {
            old_value_.resize(required, L'\0');
            DWORD length = GetEnvironmentVariableW(name_.c_str(), old_value_.data(), required);
            old_value_.resize(length);
        }
        valid_ = SetEnvironmentVariableW(name_.c_str(), value.c_str()) != FALSE;
    }

    EnvironmentOverride(const EnvironmentOverride&) = delete;
    EnvironmentOverride& operator=(const EnvironmentOverride&) = delete;

    ~EnvironmentOverride() {
        if (!valid_) {
            return;
        }
        SetEnvironmentVariableW(name_.c_str(), existed_ ? old_value_.c_str() : nullptr);
    }

    bool valid() const {
        return valid_;
    }

private:
    std::wstring name_;
    std::wstring old_value_;
    bool existed_ = false;
    bool valid_ = false;
};

std::wstring quote_argument(const std::wstring& argument) {
    if (argument.empty()) {
        return L"\"\"";
    }
    if (argument.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
        return argument;
    }

    std::wstring quoted;
    quoted.push_back(L'"');
    size_t backslashes = 0;
    for (wchar_t character : argument) {
        if (character == L'\\') {
            ++backslashes;
            continue;
        }
        if (character == L'"') {
            quoted.append(backslashes * 2 + 1, L'\\');
            quoted.push_back(L'"');
            backslashes = 0;
            continue;
        }
        quoted.append(backslashes, L'\\');
        backslashes = 0;
        quoted.push_back(character);
    }
    quoted.append(backslashes * 2, L'\\');
    quoted.push_back(L'"');
    return quoted;
}

std::wstring build_command_line(int argc, wchar_t** argv, const std::wstring& target) {
    std::wstring command_line = quote_argument(target);
    for (int index = 3; index < argc; ++index) {
        command_line.push_back(L' ');
        command_line.append(quote_argument(argv[index]));
    }
    return command_line;
}

std::filesystem::path launcher_directory() {
    std::vector<wchar_t> buffer(32768, L'\0');
    DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (length == 0 || length >= buffer.size()) {
        return {};
    }
    return std::filesystem::path(std::wstring(buffer.data(), length)).parent_path();
}

std::filesystem::path resolve_existing_path(const wchar_t* value) {
    std::error_code error;
    std::filesystem::path path(value);
    std::filesystem::path absolute = std::filesystem::absolute(path, error);
    if (error) {
        return path;
    }
    return absolute.lexically_normal();
}

uintptr_t remote_module_base(DWORD process_id, const wchar_t* module_name) {
    HANDLE snapshot = CreateToolhelp32Snapshot(
        TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32,
        process_id);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return 0;
    }
    MODULEENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    uintptr_t result = 0;
    if (Module32FirstW(snapshot, &entry) != FALSE) {
        do {
            if (_wcsicmp(entry.szModule, module_name) == 0) {
                result = reinterpret_cast<uintptr_t>(entry.modBaseAddr);
                break;
            }
        } while (Module32NextW(snapshot, &entry) != FALSE);
    }
    CloseHandle(snapshot);
    return result;
}

bool target_matches_launcher_architecture(HANDLE process) {
    using IsWow64Process2Fn = BOOL(WINAPI*)(HANDLE, USHORT*, USHORT*);
    auto is_wow64_process_2 = reinterpret_cast<IsWow64Process2Fn>(
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "IsWow64Process2"));
    if (is_wow64_process_2 != nullptr) {
        USHORT process_machine = IMAGE_FILE_MACHINE_UNKNOWN;
        USHORT native_machine = IMAGE_FILE_MACHINE_UNKNOWN;
        if (is_wow64_process_2(process, &process_machine, &native_machine) == FALSE) {
            return false;
        }
#if defined(_WIN64)
        return process_machine == IMAGE_FILE_MACHINE_UNKNOWN;
#else
        return process_machine != IMAGE_FILE_MACHINE_UNKNOWN || native_machine == IMAGE_FILE_MACHINE_I386;
#endif
    }

    BOOL target_wow64 = FALSE;
    BOOL launcher_wow64 = FALSE;
    if (IsWow64Process(process, &target_wow64) == FALSE ||
        IsWow64Process(GetCurrentProcess(), &launcher_wow64) == FALSE) {
        return false;
    }
    return target_wow64 == launcher_wow64;
}

bool inject_library(
    HANDLE process,
    DWORD process_id,
    const std::filesystem::path& dll_path,
    DWORD* failure_error) {
    std::wstring dll = dll_path.wstring();
    SIZE_T bytes = (dll.size() + 1) * sizeof(wchar_t);
    void* remote_buffer = VirtualAllocEx(
        process,
        nullptr,
        bytes,
        MEM_COMMIT | MEM_RESERVE,
        PAGE_READWRITE);
    if (remote_buffer == nullptr) {
        *failure_error = GetLastError();
        return false;
    }

    SIZE_T written = 0;
    if (WriteProcessMemory(process, remote_buffer, dll.c_str(), bytes, &written) == FALSE ||
        written != bytes) {
        *failure_error = GetLastError();
        VirtualFreeEx(process, remote_buffer, 0, MEM_RELEASE);
        return false;
    }

    HMODULE local_kernel32 = GetModuleHandleW(L"kernel32.dll");
    FARPROC local_load_library = GetProcAddress(local_kernel32, "LoadLibraryW");
    HMODULE local_owner = nullptr;
    if (local_load_library != nullptr) {
        GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(local_load_library),
            &local_owner);
    }
    wchar_t owner_path[32768]{};
    DWORD owner_length = local_owner == nullptr
        ? 0
        : GetModuleFileNameW(local_owner, owner_path, static_cast<DWORD>(_countof(owner_path)));
    std::filesystem::path owner_module_path(
        owner_length == 0 ? std::wstring{} : std::wstring(owner_path, owner_length));
    std::wstring owner_module_name = owner_module_path.filename().wstring();
    uintptr_t remote_owner = owner_module_name.empty()
        ? 0
        : remote_module_base(process_id, owner_module_name.c_str());
    if (local_kernel32 == nullptr || local_load_library == nullptr || local_owner == nullptr) {
        *failure_error = ERROR_MOD_NOT_FOUND;
        VirtualFreeEx(process, remote_buffer, 0, MEM_RELEASE);
        return false;
    }
    // Windows maps its core image sections at a common address across same-bitness processes.
    // Prefer a remote module-relative address when the suspended process already exposes its
    // loader list; otherwise use the local system-DLL address, the standard CreateRemoteThread
    // injection fallback for a just-created suspended process.
    uintptr_t remote_start = reinterpret_cast<uintptr_t>(local_load_library);
    if (remote_owner != 0) {
        uintptr_t load_library_offset = reinterpret_cast<uintptr_t>(local_load_library) -
            reinterpret_cast<uintptr_t>(local_owner);
        remote_start = remote_owner + load_library_offset;
    }
    auto remote_load_library = reinterpret_cast<LPTHREAD_START_ROUTINE>(remote_start);

    HANDLE thread = CreateRemoteThread(
        process,
        nullptr,
        0,
        remote_load_library,
        remote_buffer,
        0,
        nullptr);
    if (thread == nullptr) {
        *failure_error = GetLastError();
        VirtualFreeEx(process, remote_buffer, 0, MEM_RELEASE);
        return false;
    }

    DWORD wait_result = WaitForSingleObject(thread, kInjectionTimeoutMilliseconds);
    DWORD module_result = 0;
    bool loaded = wait_result == WAIT_OBJECT_0 &&
        GetExitCodeThread(thread, &module_result) != FALSE && module_result != 0;
    if (!loaded) {
        *failure_error = wait_result == WAIT_TIMEOUT ? ERROR_TIMEOUT : GetLastError();
    }
    CloseHandle(thread);
    VirtualFreeEx(process, remote_buffer, 0, MEM_RELEASE);
    return loaded;
}

void terminate_unobserved_process(PROCESS_INFORMATION* process) {
    if (process == nullptr || process->hProcess == nullptr) {
        return;
    }
    TerminateProcess(process->hProcess, ERROR_DLL_INIT_FAILED);
    WaitForSingleObject(process->hProcess, 5000);
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 3) {
        std::wcerr
            << L"usage: yumedisk-diagnostic-launcher.exe <target.exe> <log_dir> [target arguments...]\n"
            << L"tauri example: yumedisk-diagnostic-launcher.exe tauri-client.exe C:\\temp\\yumedisk-log \"\" C:\\temp\\yumedisk-log\n";
        return 2;
    }

    std::filesystem::path target = resolve_existing_path(argv[1]);
    std::filesystem::path log_directory = resolve_existing_path(argv[2]);
    std::error_code filesystem_error;
    if (!std::filesystem::is_regular_file(target, filesystem_error)) {
        std::wcerr << L"target executable does not exist: " << target.wstring() << L'\n';
        return 2;
    }
    filesystem_error.clear();
    std::filesystem::create_directories(log_directory, filesystem_error);
    if (filesystem_error) {
        std::wcerr << L"cannot create diagnostic directory: " << log_directory.wstring()
                   << L" (" << filesystem_error.message().c_str() << L")\n";
        return 2;
    }

    std::wstring configured_dll = read_environment(kDiagnosticDllVariable);
    std::filesystem::path diagnostic_dll = configured_dll.empty()
        ? launcher_directory() / L"yumedisk-winapi-diagnostic.dll"
        : resolve_existing_path(configured_dll.c_str());
    filesystem_error.clear();
    if (!std::filesystem::is_regular_file(diagnostic_dll, filesystem_error)) {
        std::wcerr << L"diagnostic DLL does not exist: " << diagnostic_dll.wstring() << L'\n';
        return 2;
    }

    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    std::wstring event_suffix = std::to_wstring(GetCurrentProcessId()) + L"_" +
        std::to_wstring(static_cast<unsigned long long>(counter.QuadPart));
    std::wstring ready_event_name = L"Local\\YumeDiskWinApiDiagnosticReady_" + event_suffix;
    std::wstring failed_event_name = L"Local\\YumeDiskWinApiDiagnosticFailed_" + event_suffix;

    HANDLE ready_event = CreateEventW(nullptr, TRUE, FALSE, ready_event_name.c_str());
    HANDLE failed_event = CreateEventW(nullptr, TRUE, FALSE, failed_event_name.c_str());
    if (ready_event == nullptr || failed_event == nullptr) {
        DWORD error = GetLastError();
        if (ready_event != nullptr) {
            CloseHandle(ready_event);
        }
        if (failed_event != nullptr) {
            CloseHandle(failed_event);
        }
        return report_error(L"CreateEventW", error);
    }

    std::wstring command_line = build_command_line(argc, argv, target.wstring());
    std::vector<wchar_t> mutable_command_line(command_line.begin(), command_line.end());
    mutable_command_line.push_back(L'\0');
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};

    BOOL created = FALSE;
    DWORD create_error = ERROR_SUCCESS;
    {
        EnvironmentOverride directory_override(
            kDiagnosticDirectoryVariable,
            log_directory.wstring());
        EnvironmentOverride ready_override(kReadyEventVariable, ready_event_name);
        EnvironmentOverride failed_override(kFailedEventVariable, failed_event_name);
        if (!directory_override.valid() || !ready_override.valid() || !failed_override.valid()) {
            create_error = GetLastError();
        } else {
            std::wstring working_directory = target.parent_path().wstring();
            created = CreateProcessW(
                target.c_str(),
                mutable_command_line.data(),
                nullptr,
                nullptr,
                FALSE,
                CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT,
                nullptr,
                working_directory.empty() ? nullptr : working_directory.c_str(),
                &startup,
                &process);
            if (created == FALSE) {
                create_error = GetLastError();
            }
        }
    }

    if (created == FALSE) {
        CloseHandle(ready_event);
        CloseHandle(failed_event);
        return report_error(L"CreateProcessW", create_error);
    }

    if (!target_matches_launcher_architecture(process.hProcess)) {
        terminate_unobserved_process(&process);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        CloseHandle(ready_event);
        CloseHandle(failed_event);
        std::wcerr << L"target and diagnostic launcher architectures do not match\n";
        return 3;
    }

    DWORD injection_error = ERROR_SUCCESS;
    if (!inject_library(process.hProcess, process.dwProcessId, diagnostic_dll, &injection_error)) {
        terminate_unobserved_process(&process);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        CloseHandle(ready_event);
        CloseHandle(failed_event);
        return report_error(L"DLL injection", injection_error);
    }

    HANDLE wait_handles[] = {ready_event, failed_event, process.hProcess};
    DWORD status = WaitForMultipleObjects(
        static_cast<DWORD>(_countof(wait_handles)),
        wait_handles,
        FALSE,
        kInjectionTimeoutMilliseconds);
    if (status != WAIT_OBJECT_0) {
        DWORD failure = status == WAIT_OBJECT_0 + 1
            ? ERROR_DLL_INIT_FAILED
            : (status == WAIT_TIMEOUT ? ERROR_TIMEOUT : ERROR_PROCESS_ABORTED);
        terminate_unobserved_process(&process);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        CloseHandle(ready_event);
        CloseHandle(failed_event);
        return report_error(L"diagnostic hook readiness", failure);
    }

    if (ResumeThread(process.hThread) == static_cast<DWORD>(-1)) {
        DWORD error = GetLastError();
        terminate_unobserved_process(&process);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        CloseHandle(ready_event);
        CloseHandle(failed_event);
        return report_error(L"ResumeThread", error);
    }

    std::wcout << L"diagnostic active: pid=" << process.dwProcessId
               << L" log_dir=" << log_directory.wstring() << L'\n'
               << std::flush;
    CloseHandle(process.hThread);
    CloseHandle(ready_event);
    CloseHandle(failed_event);

    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD exit_code = 1;
    GetExitCodeProcess(process.hProcess, &exit_code);
    CloseHandle(process.hProcess);
    return static_cast<int>(exit_code);
}
