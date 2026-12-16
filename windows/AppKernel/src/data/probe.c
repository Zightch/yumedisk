#include "data/probe.h"
#include "disk/disk.h"

static UINT32 AkWriteProbeBucket(UINT32 count)
{
    return (count <= 1u) ? 0u : (count < 4u) ? 1u : (count < 8u) ? 2u : 3u;
}

void AkWriteRecordBatchProbe(
    AK_DISK* disk,
    UINT32 posted_count,
    UINT32 filled_count)
{
    AK_WRITE_PROBE* probe = &disk->WriteProbe;
    LONG64 active;
    LONG64 previous;

    (void)InterlockedIncrement64(&probe->Completions);
    (void)InterlockedAdd64(&probe->Filled, filled_count);
    (void)InterlockedAdd64(&probe->Posted, posted_count);
    (void)InterlockedIncrement64(&probe->FilledHist[AkWriteProbeBucket(filled_count)]);
    (void)InterlockedIncrement64(&probe->PostedHist[AkWriteProbeBucket(posted_count)]);

    active = AkAtomicRead(&disk->WriteBatch.Active);
    (void)InterlockedExchange64(&probe->Active, active);
    previous = (LONG64)AkAtomicRead64(&probe->ActiveMax);
    while (previous < active) {
        LONG64 observed = InterlockedCompareExchange64(&probe->ActiveMax, active, previous);
        if (observed == previous) {
            break;
        }
        previous = observed;
    }
}

/* 仅在所有写线程退出后读取，此时计数器不再变化。 */
void AkDiskLogWriteProbe(const AK_DISK* disk)
{
    const AK_SESSION* session = disk->Session;
    const AK_WRITE_PROBE* probe = &disk->WriteProbe;
    if (!AkProbeEnabled() || session == NULL || session->LogFn == NULL) {
        return;
    }

    AkLogWrite(
        session->LogFn,
        session->LogCtx,
        AK_LOG_INFO,
        "[ak] write-probe target=%u wcompletions=%lld wfilled=%lld wposted=%lld "
        "wposthist=%lld/%lld/%lld/%lld wfillhist=%lld/%lld/%lld/%lld "
        "wgrow=%lld wshrink=%lld wactive=%lld/%lld",
        disk->Handle,
        probe->Completions, probe->Filled, probe->Posted,
        probe->PostedHist[0], probe->PostedHist[1], probe->PostedHist[2], probe->PostedHist[3],
        probe->FilledHist[0], probe->FilledHist[1], probe->FilledHist[2], probe->FilledHist[3],
        probe->Grow, probe->Shrink, probe->Active, probe->ActiveMax);
}
