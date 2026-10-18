#pragma once

#include "disk/internal.h"

AK_STATUS AkDiskStartWorkers(
    AK_DISK* disk);

void AkDiskStopWorkers(
    AK_DISK* disk);

void AkDiskSignalWorkerStop(
    AK_DISK* disk);

AK_STATUS AkDiskStartEventWorker(
    AK_DISK* disk);
