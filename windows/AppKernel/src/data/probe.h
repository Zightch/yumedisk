#pragma once

#include "common/internal.h"

struct AK_DISK;

typedef struct AK_WRITE_PROBE {
    volatile LONG64 Completions;
    volatile LONG64 Filled;
    volatile LONG64 Posted;
    volatile LONG64 PostedHist[4];
    volatile LONG64 FilledHist[4];
    volatile LONG64 Grow;
    volatile LONG64 Shrink;
    volatile LONG64 Active;
    volatile LONG64 ActiveMax;
} AK_WRITE_PROBE;

void AkWriteRecordBatchProbe(struct AK_DISK* disk, UINT32 posted_count, UINT32 filled_count);
void AkDiskLogWriteProbe(const struct AK_DISK* disk);
