//! Single validation boundary for session and disk configuration.

use crate::appkernel::{AkDiskParams, YUMEDISK_FRIENDLY_NAME_MAX_CHARS};
use crate::error::{CreateDiskErrorKind, SessionError};
use crate::types::{
    DiskParams, FRIENDLY_NAME_MAX_CODE_UNITS, MAX_ACK_BATCH_MAX_RANGES, SECTOR_ALIGNMENT_BYTES,
    SessionConfig,
};

pub(crate) fn validate_session_config(config: &SessionConfig) -> Result<(), SessionError> {
    if config.initial_response_queue_capacity == 0
        || config.initial_session_notice_queue_capacity == 0
    {
        return Err(SessionError::InvalidConfig);
    }
    Ok(())
}

/// Validated, encoded disk parameters ready to be placed into `AK_DISK_PARAMS`.
pub(crate) struct ValidatedDiskParams {
    pub(crate) friendly_name: [u16; YUMEDISK_FRIENDLY_NAME_MAX_CHARS],
}

/* 与 KMDF 建盘校验和 AppKernel 参数上限保持一致，越界在入口直接判 InvalidConfig。 */
const SMALL_WRITE_BYTES: u32 = 64 * 1024;
const MAX_QUEUE_DEPTH: u32 = 64 * 256;
const MAX_WORKERS: u16 = 256;
const MAX_SLOTS_PER_WRITE_WORKER: u64 = 64;

pub(crate) fn validate_disk_params(
    params: &DiskParams,
    media_size_bytes: u64,
    page_delivery: bool,
) -> Result<ValidatedDiskParams, CreateDiskErrorKind> {
    if params.sector_size == 0 || !params.sector_size.is_multiple_of(SECTOR_ALIGNMENT_BYTES) {
        return Err(CreateDiskErrorKind::InvalidConfig);
    }
    if !page_delivery && !SMALL_WRITE_BYTES.is_multiple_of(params.sector_size) {
        return Err(CreateDiskErrorKind::InvalidConfig);
    }
    if media_size_bytes == 0 || !media_size_bytes.is_multiple_of(u64::from(params.sector_size)) {
        return Err(CreateDiskErrorKind::MediaSizeMismatch);
    }
    if params.queue_depth == 0
        || params.queue_depth > MAX_QUEUE_DEPTH
        || params.read_worker_count == 0
        || params.read_worker_count > MAX_WORKERS
        || params.write_worker_count == 0
        || params.write_worker_count > MAX_WORKERS
    {
        return Err(CreateDiskErrorKind::InvalidConfig);
    }
    if !page_delivery {
        /* 槽路径：写槽大小按扇区对齐，64 KiB 小槽也必须按扇区对齐，
        并且单个写 worker 最多等 64 个槽事件（WaitForMultipleObjects 上限）。 */
        if params.write_slot_bytes < params.sector_size
            || !params.write_slot_bytes.is_multiple_of(params.sector_size)
        {
            return Err(CreateDiskErrorKind::InvalidConfig);
        }
        let slots_per_worker =
            (u64::from(params.queue_depth) + u64::from(params.write_worker_count) - 1)
                / u64::from(params.write_worker_count);
        if slots_per_worker > MAX_SLOTS_PER_WRITE_WORKER {
            return Err(CreateDiskErrorKind::InvalidConfig);
        }
    } else if params.write_slot_bytes == 0 {
        return Err(CreateDiskErrorKind::InvalidConfig);
    }
    if params.ack_batch_max_ranges == 0 || params.ack_batch_max_ranges > MAX_ACK_BATCH_MAX_RANGES {
        return Err(CreateDiskErrorKind::InvalidConfig);
    }
    let friendly_name =
        encode_friendly_name(&params.friendly_name).ok_or(CreateDiskErrorKind::InvalidConfig)?;
    Ok(ValidatedDiskParams { friendly_name })
}

fn encode_friendly_name(name: &str) -> Option<[u16; YUMEDISK_FRIENDLY_NAME_MAX_CHARS]> {
    let units: Vec<u16> = name.encode_utf16().collect();
    if units.len() > FRIENDLY_NAME_MAX_CODE_UNITS || units.contains(&0) {
        return None;
    }
    let mut target = [0u16; YUMEDISK_FRIENDLY_NAME_MAX_CHARS];
    target[..units.len()].copy_from_slice(&units);
    Some(target)
}

pub(crate) fn build_ak_disk_params(
    params: &DiskParams,
    validated: &ValidatedDiskParams,
    disk_size_bytes: u64,
    client_token: u32,
    page_section: Option<u64>,
) -> AkDiskParams {
    let page_delivery = page_section.is_some();
    AkDiskParams {
        ClientToken: client_token,
        SectorSize: params.sector_size,
        DiskSizeBytes: disk_size_bytes,
        QueueDepth: params.queue_depth,
        WriteSlotBytes: params.write_slot_bytes,
        ReadWorkerCount: params.read_worker_count,
        WriteWorkerCount: params.write_worker_count,
        AckBatchMaxRanges: params.ack_batch_max_ranges,
        ReadOnly: u32::from(params.read_only),
        PageDelivery: u32::from(page_delivery),
        MediaSection: page_section.unwrap_or(0),
        FriendlyName: validated.friendly_name,
    }
}
