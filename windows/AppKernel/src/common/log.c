#include "common/internal.h"

#include <stdarg.h>
#include <stdio.h>

volatile LONG g_AkProbeEnabled = 0;
static volatile LONG64 g_AkProbeTicksPerSecond = 0;

LONG64 AkProbeNow(void)
{
    LARGE_INTEGER counter;

    QueryPerformanceCounter(&counter);
    return counter.QuadPart;
}

UINT32 AkProbeTicksPerUs(void)
{
    LONG64 frequency;

    frequency = (LONG64)AkAtomicRead64(&g_AkProbeTicksPerSecond);
    if (frequency == 0) {
        LARGE_INTEGER value;

        QueryPerformanceFrequency(&value);
        frequency = value.QuadPart;
        (void)AkAtomicSet64(&g_AkProbeTicksPerSecond, frequency);
    }
    if (frequency <= 1000000) {
        return 1u;
    }
    return (UINT32)(frequency / 1000000);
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
