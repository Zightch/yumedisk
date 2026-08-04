#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "runtime/hook_context.h"

#include <windows.h>

#include <cwchar>

namespace yddr::winapi {
namespace {

thread_local bool g_inside_hook = false;
thread_local bool g_hook_suppressed = false;
thread_local bool g_thread_classified = false;
thread_local bool g_diagnostic_thread = false;

using GetThreadDescriptionFn = HRESULT(WINAPI*)(HANDLE, PWSTR*);

bool starts_with(const wchar_t* value, const wchar_t* prefix) noexcept {
    if (value == nullptr || prefix == nullptr) {
        return false;
    }
    const size_t length = std::wcslen(prefix);
    return std::wcsncmp(value, prefix, length) == 0;
}

bool classify_diagnostic_thread() noexcept {
    const DWORD saved_error = GetLastError();
    HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    auto get_description = kernel32 == nullptr
        ? nullptr
        : reinterpret_cast<GetThreadDescriptionFn>(
              GetProcAddress(kernel32, "GetThreadDescription"));
    PWSTR description = nullptr;
    const bool diagnostic = get_description != nullptr &&
        SUCCEEDED(get_description(GetCurrentThread(), &description)) &&
        (starts_with(description, L"yumedisk-diagnostic-") ||
         starts_with(description, L"yddr-diagnostic-"));
    if (description != nullptr) {
        LocalFree(description);
    }
    SetLastError(saved_error);
    return diagnostic;
}

} // namespace

bool hook_thread_inside() noexcept {
    return g_inside_hook;
}

void set_hook_thread_inside(bool inside) noexcept {
    g_inside_hook = inside;
}

bool hook_thread_suppressed() noexcept {
    if (g_hook_suppressed) {
        return true;
    }
    if (!g_thread_classified) {
        g_diagnostic_thread = classify_diagnostic_thread();
        g_thread_classified = true;
    }
    return g_diagnostic_thread;
}

void set_hook_thread_suppressed(bool suppressed) noexcept {
    g_hook_suppressed = suppressed;
}

ScopedHookSuppression::ScopedHookSuppression() noexcept
    : previous_(g_hook_suppressed) {
    g_hook_suppressed = true;
}

ScopedHookSuppression::~ScopedHookSuppression() {
    g_hook_suppressed = previous_;
}

} // namespace yddr::winapi
