#include "domain/thread_process.h"

#include "hook/catalog.h"
#include "runtime/observer.h"

namespace yddr::winapi {

HANDLE WINAPI hook_create_thread(
    LPSECURITY_ATTRIBUTES attributes,
    SIZE_T stack_bytes,
    LPTHREAD_START_ROUTINE start,
    LPVOID context,
    DWORD flags,
    LPDWORD thread_id) noexcept {
    Observer& observer = Observer::instance();
    CreateThreadFn real = observer.real().create_thread;
    if (real == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return nullptr;
    }
    if (!observer.try_enter_hook()) {
        return real(attributes, stack_bytes, start, context, flags, thread_id);
    }
    const uint64_t begin = observer.qpc_now();
    HANDLE result = real(attributes, stack_bytes, start, context, flags, thread_id);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    DWORD created_thread_id = 0;
    if (thread_id != nullptr) {
        __try {
            created_thread_id = *thread_id;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            created_thread_id = 0;
        }
    }
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_CREATE_THREAD,
        begin,
        end);
    event.object = reinterpret_cast<uint64_t>(result);
    event.overlapped = reinterpret_cast<uint64_t>(start);
    event.return_value = reinterpret_cast<int64_t>(result);
    event.raw_error = result == nullptr ? static_cast<int32_t>(last_error) : 0;
    event.requested_bytes = flags;
    event.completed_bytes = created_thread_id;
    event.auxiliary = stack_bytes;
    if (result == nullptr) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    event.last_error = last_error;
    event.wsa_error = wsa_error;
    observer.submit(event, result == nullptr);
    observer.leave_hook(last_error, wsa_error);
    return result;
}

BOOL WINAPI hook_terminate_process(HANDLE process, UINT exit_code) noexcept {
    Observer& observer = Observer::instance();
    TerminateProcessFn real = observer.real().terminate_process;
    if (real == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }
    if (!observer.try_enter_hook()) {
        return real(process, exit_code);
    }
    const uint64_t begin = observer.qpc_now();
    const BOOL result = real(process, exit_code);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_TERMINATE_PROCESS,
        begin,
        end);
    event.object = reinterpret_cast<uint64_t>(process);
    event.return_value = result;
    event.raw_error = result == FALSE ? static_cast<int32_t>(last_error) : 0;
    event.auxiliary = exit_code;
    if (result == FALSE) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    event.last_error = last_error;
    event.wsa_error = wsa_error;
    observer.submit(event, result == FALSE);
    observer.leave_hook(last_error, wsa_error);
    return result;
}

VOID WINAPI hook_exit_process(UINT exit_code) noexcept {
    Observer& observer = Observer::instance();
    ExitProcessFn real = observer.real().exit_process;
    if (real == nullptr) {
        return;
    }
    if (!observer.try_enter_hook()) {
        real(exit_code);
        return;
    }
    const uint64_t now = observer.qpc_now();
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_EXIT_PROCESS,
        now,
        now);
    event.return_value = static_cast<int64_t>(exit_code);
    event.auxiliary = exit_code;
    event.last_error = last_error;
    event.wsa_error = wsa_error;
    observer.submit(event, true);
    observer.leave_hook(last_error, wsa_error);
    real(exit_code);
}

void register_thread_process_hooks(HookCatalog& catalog, RealApis& real) noexcept {
#define YDDR_THREAD_HOOK(name, api, field, hook) \
    (void)catalog.add({SystemModule::Kernel, name, api, YDDR_WINAPI_DOMAIN_THREAD_PROCESS, \
        function_address(real.field), function_address(&hook)})
    YDDR_THREAD_HOOK("CreateThread", YDDR_WINAPI_API_CREATE_THREAD, create_thread, hook_create_thread);
    YDDR_THREAD_HOOK("TerminateProcess", YDDR_WINAPI_API_TERMINATE_PROCESS, terminate_process, hook_terminate_process);
    YDDR_THREAD_HOOK("ExitProcess", YDDR_WINAPI_API_EXIT_PROCESS, exit_process, hook_exit_process);
#undef YDDR_THREAD_HOOK
}

} // namespace yddr::winapi
