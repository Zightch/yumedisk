#pragma once

#include "defs.h"

PVOID YdAlloc(SIZE_T Bytes, ULONG Tag);
VOID YdFree(PVOID Ptr);
