#include "runtime/observer.h"
#include "runtime/hook_context.h"
#include "yddr_winapi.h"

static_assert(sizeof(void*) == 8, "yddr-winapi only supports x64 hosts");
static_assert(sizeof(YddrAbiVersion) == 8, "unexpected YDDR ABI version layout");
static_assert(sizeof(YddrWinApiEvent) == 408, "unexpected YDDR WinAPI event layout");
static_assert(sizeof(YddrWinApiCoverageRecord) == 320, "unexpected coverage record layout");
static_assert(sizeof(YddrWinApiCoverageQuery) == 56, "unexpected coverage query layout");
static_assert(sizeof(YddrWinApiHost) == 32, "unexpected YDDR WinAPI host layout");
static_assert(sizeof(YddrWinApiSessionConfig) == 32, "unexpected YDDR session layout");
static_assert(sizeof(YddrWinApiIncidentActivation) == 32, "unexpected incident activation layout");
static_assert(sizeof(YddrWinApiStatus) == 144, "unexpected YDDR status layout");

extern "C" {

uint32_t YDDR_WINAPI_CALL yddr_winapi_get_abi_version(YddrAbiVersion* version) {
    if (version == nullptr) {
        return YDDR_WINAPI_RESULT_INVALID_ARGUMENT;
    }
    version->struct_bytes = sizeof(YddrAbiVersion);
    version->major = YDDR_ABI_MAJOR;
    version->minor = YDDR_ABI_MINOR;
    return YDDR_WINAPI_RESULT_OK;
}

uint32_t YDDR_WINAPI_CALL yddr_winapi_initialize(const YddrWinApiHost* host) {
    try {
        yddr::winapi::ScopedHookSuppression suppression;
        return yddr::winapi::Observer::instance().initialize(host);
    } catch (...) {
        return YDDR_WINAPI_RESULT_SYSTEM_ERROR;
    }
}

uint32_t YDDR_WINAPI_CALL yddr_winapi_start_session(
    const YddrWinApiSessionConfig* config) {
    try {
        yddr::winapi::ScopedHookSuppression suppression;
        return yddr::winapi::Observer::instance().start_session(config);
    } catch (...) {
        return YDDR_WINAPI_RESULT_SYSTEM_ERROR;
    }
}

uint32_t YDDR_WINAPI_CALL yddr_winapi_activate_incident(
    const YddrWinApiIncidentActivation* activation) {
    try {
        yddr::winapi::ScopedHookSuppression suppression;
        return yddr::winapi::Observer::instance().activate_incident(activation);
    } catch (...) {
        return YDDR_WINAPI_RESULT_SYSTEM_ERROR;
    }
}

uint32_t YDDR_WINAPI_CALL yddr_winapi_stop_session(uint32_t timeout_ms) {
    try {
        yddr::winapi::ScopedHookSuppression suppression;
        return yddr::winapi::Observer::instance().stop_session(timeout_ms);
    } catch (...) {
        return YDDR_WINAPI_RESULT_SYSTEM_ERROR;
    }
}

uint32_t YDDR_WINAPI_CALL yddr_winapi_query_status(YddrWinApiStatus* status) {
    try {
        yddr::winapi::ScopedHookSuppression suppression;
        return yddr::winapi::Observer::instance().query_status(status);
    } catch (...) {
        return YDDR_WINAPI_RESULT_SYSTEM_ERROR;
    }
}

uint32_t YDDR_WINAPI_CALL yddr_winapi_query_coverage(YddrWinApiCoverageQuery* query) {
    try {
        yddr::winapi::ScopedHookSuppression suppression;
        return yddr::winapi::Observer::instance().query_coverage(query);
    } catch (...) {
        return YDDR_WINAPI_RESULT_SYSTEM_ERROR;
    }
}

uint32_t YDDR_WINAPI_CALL yddr_winapi_shutdown(uint32_t timeout_ms) {
    try {
        yddr::winapi::ScopedHookSuppression suppression;
        return yddr::winapi::Observer::instance().shutdown(timeout_ms);
    } catch (...) {
        return YDDR_WINAPI_RESULT_SYSTEM_ERROR;
    }
}

} // extern "C"
