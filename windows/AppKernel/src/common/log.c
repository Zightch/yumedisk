#include "common/internal.h"

#include <stdarg.h>
#include <stdio.h>

volatile LONG g_AkProbeEnabled = 0;

void AkConfigureProbe(void)
{
    WCHAR value[8];
    DWORD length = GetEnvironmentVariableW(L"YUMEDISK_AK_PROBE", value, ARRAYSIZE(value));
    /* 缓冲区不足时返回所需长度，不能读取首字符。 */
    BOOLEAN enabled = length > 0 && length < ARRAYSIZE(value) && value[0] != L'0';
    (void)AkAtomicSet(&g_AkProbeEnabled, enabled);
}

void AkLogWrite(AK_LOG_FN log_fn, void* log_ctx, INT level, const char* format, ...)
{
    char buffer[1024];
    va_list arguments;

    if ((log_fn == NULL) || (format == NULL)) {
        return;
    }

    va_start(arguments, format);
    (void)vsnprintf(buffer, sizeof(buffer), format, arguments);
    va_end(arguments);
    buffer[sizeof(buffer) - 1u] = '\0';

    log_fn(log_ctx, level, buffer);
}

UINT64 AkTickMs(void)
{
    return (UINT64)GetTickCount64();
}

void AkDelayMs(DWORD milliseconds)
{
    if (milliseconds != 0u) {
        Sleep(milliseconds);
    }
}
