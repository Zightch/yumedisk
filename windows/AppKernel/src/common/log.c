#include "common/internal.h"

#include <stdarg.h>
#include <stdio.h>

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
