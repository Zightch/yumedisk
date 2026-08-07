#pragma once

#include <stdint.h>

#define YDDR_ABI_MAJOR 1
#define YDDR_ABI_MINOR 3

typedef struct YddrAbiVersion {
    uint32_t struct_bytes;
    uint16_t major;
    uint16_t minor;
} YddrAbiVersion;
