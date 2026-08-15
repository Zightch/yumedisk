#include "coverage/policy.h"
#include "yddr_winapi.h"

#include <cstdio>

namespace {

bool expect_policy(
    const char* module,
    const char* function,
    bool ordinal,
    uint16_t classification,
    uint16_t domain,
    uint16_t reason) noexcept {
    const yddr::winapi::CoveragePolicy policy =
        yddr::winapi::classify_unhooked_api(module, function, ordinal);
    if (policy.classification == classification && policy.domain == domain &&
        policy.reason == reason) {
        return true;
    }
    std::fprintf(
        stderr,
        "unexpected policy module=%s function=%s classification=%u domain=%u reason=%u\n",
        module,
        function,
        policy.classification,
        policy.domain,
        policy.reason);
    return false;
}

} // namespace

int main() {
    bool valid = true;
    valid &= expect_policy(
        "user32.dll",
        "GetMessageW",
        false,
        YDDR_WINAPI_COVERAGE_EXCLUDED,
        YDDR_WINAPI_DOMAIN_OTHER,
        YDDR_WINAPI_COVERAGE_REASON_OUTSIDE_DIAGNOSTIC_SCOPE);
    valid &= expect_policy(
        "uxtheme.dll",
        "#104",
        true,
        YDDR_WINAPI_COVERAGE_EXCLUDED,
        YDDR_WINAPI_DOMAIN_OTHER,
        YDDR_WINAPI_COVERAGE_REASON_OUTSIDE_DIAGNOSTIC_SCOPE);
    valid &= expect_policy(
        "kernel32.dll",
        "SleepConditionVariableSRW",
        false,
        YDDR_WINAPI_COVERAGE_EXCLUDED,
        YDDR_WINAPI_DOMAIN_WAIT_SYNC,
        YDDR_WINAPI_COVERAGE_REASON_HIGH_FREQUENCY_DEFERRED);
    valid &= expect_policy(
        "kernel32.dll",
        "CreatePipe",
        false,
        YDDR_WINAPI_COVERAGE_EXCLUDED,
        YDDR_WINAPI_DOMAIN_OTHER,
        YDDR_WINAPI_COVERAGE_REASON_SETUP_OR_METADATA_ONLY);
    valid &= expect_policy(
        "kernel32.dll",
        "CopyFileExW",
        false,
        YDDR_WINAPI_COVERAGE_EXCLUDED,
        YDDR_WINAPI_DOMAIN_FILE_DEVICE,
        YDDR_WINAPI_COVERAGE_REASON_OUTSIDE_DIAGNOSTIC_SCOPE);
    valid &= expect_policy(
        "kernel32.dll",
        "WakeAllConditionVariable",
        false,
        YDDR_WINAPI_COVERAGE_EXCLUDED,
        YDDR_WINAPI_DOMAIN_WAIT_SYNC,
        YDDR_WINAPI_COVERAGE_REASON_HIGH_FREQUENCY_DEFERRED);
    valid &= expect_policy(
        "kernel32.dll",
        "LCIDToLocaleName",
        false,
        YDDR_WINAPI_COVERAGE_EXCLUDED,
        YDDR_WINAPI_DOMAIN_OTHER,
        YDDR_WINAPI_COVERAGE_REASON_OUTSIDE_DIAGNOSTIC_SCOPE);
    valid &= expect_policy(
        "ntdll.dll",
        "RtlGetVersion",
        false,
        YDDR_WINAPI_COVERAGE_EXCLUDED,
        YDDR_WINAPI_DOMAIN_OTHER,
        YDDR_WINAPI_COVERAGE_REASON_OUTSIDE_DIAGNOSTIC_SCOPE);
    valid &= expect_policy(
        "kernel32.dll",
        "FutureUnknownApi",
        false,
        YDDR_WINAPI_COVERAGE_UNKNOWN,
        YDDR_WINAPI_DOMAIN_UNKNOWN,
        YDDR_WINAPI_COVERAGE_REASON_UNKNOWN_SIGNATURE);
    valid &= expect_policy(
        "kernel32.dll",
        "#65535",
        true,
        YDDR_WINAPI_COVERAGE_UNKNOWN,
        YDDR_WINAPI_DOMAIN_UNKNOWN,
        YDDR_WINAPI_COVERAGE_REASON_UNKNOWN_ORDINAL);
    if (!valid) {
        return 1;
    }
    std::puts("yddr-winapi coverage policy probe passed");
    return 0;
}
