#pragma once

#include "disk/disk.h"

#include "event/event.h"
#include "protocol/protocol.h"
#include "session/session.h"

#include <stdio.h>
#include <string.h>

#define AK_DISK_WORKER_KIND_READ 1u
#define AK_DISK_WORKER_KIND_WRITE 2u
#define AK_DISK_WORKER_KIND_ACK 3u
#define AK_DISK_WORKER_KIND_EVENT 4u

/* 混合写槽：四分之一的槽保持全尺寸，接大块写；其余只要这么大的数据区，
   小写投递时每次映射的页数跟着实际写大小走。 */
#define AK_DISK_SMALL_WRITE_SLOT_BYTES (64u * 1024u)

#define AK_DISK_SLOT_ENGINE_POLL_MS 10u
#define AK_DISK_SLOT_ENGINE_IDLE_POLL_MAX_MS 200u
