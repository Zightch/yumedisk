#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

extern "C" __declspec(dllexport) DWORD WINAPI yddr_fixture_get_last_error() {
    return GetLastError();
}
