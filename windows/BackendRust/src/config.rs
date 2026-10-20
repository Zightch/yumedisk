use crate::appkernel;
use crate::appkernel::YUMEDISK_FRIENDLY_NAME_MAX_CHARS;
use crate::error::BackendError;
use crate::media::Media;
use crate::types::DiskConfig;
use crate::types::SECTOR_ALIGNMENT_BYTES;
use crate::types::SessionConfig;
use crate::types::YUMEDISK_MAX_TARGETS;
use crate::types::YUMEDISK_MAX_USABLE_TARGET_ID;

pub fn validate_session_config(session_config: &SessionConfig) -> Result<(), BackendError> {
    if session_config.heartbeat_interval_ms == 0 {
        return Err(BackendError::InvalidHeartbeatIntervalMs);
    }
    if session_config.initial_response_queue_capacity == 0 {
        return Err(BackendError::InvalidInitialResponseQueueCapacity);
    }
    if session_config.initial_session_notice_queue_capacity == 0 {
        return Err(BackendError::InvalidInitialSessionNoticeQueueCapacity);
    }
    Ok(())
}

pub fn validate_disk_config(disk_config: &DiskConfig) -> Result<(), BackendError> {
    if disk_config.target_id != YUMEDISK_MAX_TARGETS
        && disk_config.target_id > YUMEDISK_MAX_USABLE_TARGET_ID
    {
        return Err(BackendError::InvalidTargetId);
    }
    if disk_config.sector_size == 0 || disk_config.sector_size % SECTOR_ALIGNMENT_BYTES != 0 {
        return Err(BackendError::InvalidSectorSize);
    }
    if disk_config.disk_size_bytes == 0
        || disk_config.disk_size_bytes % u64::from(disk_config.sector_size) != 0
    {
        return Err(BackendError::InvalidDiskSizeBytes);
    }
    if disk_config.queue_depth == 0 {
        return Err(BackendError::InvalidQueueDepth);
    }
    if disk_config.write_slot_bytes == 0 {
        return Err(BackendError::InvalidWriteSlotBytes);
    }
    if disk_config.read_split_bytes != 0
        && (disk_config.read_split_bytes < disk_config.sector_size
            || disk_config.read_split_bytes % disk_config.sector_size != 0)
    {
        return Err(BackendError::InvalidReadSplitBytes);
    }
    if disk_config.read_worker_count == 0 {
        return Err(BackendError::InvalidReadWorkerCount);
    }
    if disk_config.write_worker_count == 0 {
        return Err(BackendError::InvalidWriteWorkerCount);
    }
    /* 驱动按 YUMEDISK_WRITE_ACK_MAX_RANGES 在栈上记一批 ack 的失败明细，
       超过上限的批会被整条拒绝。 */
    if disk_config.ack_batch_max_ranges == 0 || disk_config.ack_batch_max_ranges > 128 {
        return Err(BackendError::InvalidAckBatchMaxRanges);
    }
    Ok(())
}

pub fn validate_create_disk_inputs(
    disk_config: &DiskConfig,
    media: Option<&dyn Media>,
) -> Result<(), BackendError> {
    let media = media.ok_or(BackendError::InvalidMediaInstance)?;
    validate_disk_config(disk_config)?;
    if media.size_bytes() != disk_config.disk_size_bytes {
        return Err(BackendError::MediaSizeMismatch);
    }
    Ok(())
}

pub(crate) fn build_ak_open_params(
    session_config: &SessionConfig,
    log_fn: Option<appkernel::AkLogFn>,
    log_ctx: *mut core::ffi::c_void,
) -> appkernel::AkOpenParams {
    appkernel::AkOpenParams {
        heartbeat_interval_ms: session_config.heartbeat_interval_ms,
        initial_response_queue_capacity: session_config.initial_response_queue_capacity,
        initial_session_notice_queue_capacity: session_config.initial_session_notice_queue_capacity,
        log_fn,
        log_ctx,
    }
}

pub(crate) fn build_ak_disk_params(
    disk_config: &DiskConfig,
    media_section: u64,
) -> appkernel::AkDiskParams {
    let mut friendly_name = [0u16; YUMEDISK_FRIENDLY_NAME_MAX_CHARS];
    let mut name_length = 0usize;
    for character in disk_config.friendly_name.chars() {
        let mut encoded_character = [0u16; 2];
        let encoded_character = character.encode_utf16(&mut encoded_character);
        if name_length + encoded_character.len() >= YUMEDISK_FRIENDLY_NAME_MAX_CHARS {
            break;
        }
        friendly_name[name_length..name_length + encoded_character.len()]
            .copy_from_slice(encoded_character);
        name_length += encoded_character.len();
    }

    appkernel::AkDiskParams {
        target_id: disk_config.target_id,
        sector_size: disk_config.sector_size,
        disk_size_bytes: disk_config.disk_size_bytes,
        queue_depth: disk_config.queue_depth,
        write_slot_bytes: disk_config.write_slot_bytes,
        read_split_bytes: disk_config.read_split_bytes,
        read_worker_count: disk_config.read_worker_count,
        write_worker_count: disk_config.write_worker_count,
        ack_batch_max_ranges: disk_config.ack_batch_max_ranges,
        read_only: u32::from(disk_config.read_only),
        media_section,
        friendly_name,
    }
}

#[cfg(test)]
mod tests {
    use super::build_ak_disk_params;
    use super::validate_disk_config;
    use crate::appkernel::YUMEDISK_FRIENDLY_NAME_MAX_CHARS;
    use crate::types::DiskConfig;

    #[test]
    fn default_disk_config_uses_new_queue_defaults() {
        let config = DiskConfig {
            disk_size_bytes: 1024 * 1024,
            ..DiskConfig::default()
        };

        assert_eq!(config.sector_size, 512);
        assert_eq!(config.queue_depth, 96);
        assert_eq!(config.write_slot_bytes, 1024 * 1024);
        assert_eq!(config.read_split_bytes, 0);
        assert_eq!(config.read_worker_count, 4);
        assert_eq!(config.write_worker_count, 4);
        assert_eq!(config.ack_batch_max_ranges, 96);
        assert_eq!(config.friendly_name, "Zightch YumeDisk");
        assert!(validate_disk_config(&config).is_ok());
    }

    #[test]
    fn disk_config_rejects_misaligned_read_split_bytes() {
        let config = DiskConfig {
            disk_size_bytes: 1024 * 1024,
            read_split_bytes: 513,
            ..DiskConfig::default()
        };

        assert!(validate_disk_config(&config).is_err());
    }

    #[test]
    fn disk_config_rejects_sector_size_without_512_alignment() {
        let config = DiskConfig {
            disk_size_bytes: 3 * 1024,
            sector_size: 513,
            ..DiskConfig::default()
        };

        assert!(validate_disk_config(&config).is_err());
    }

    #[test]
    fn friendly_name_is_limited_to_the_protocol_buffer_without_splitting_utf16() {
        let config = DiskConfig {
            friendly_name: format!(
                "{}{}",
                "a".repeat(YUMEDISK_FRIENDLY_NAME_MAX_CHARS - 2),
                char::from_u32(0x10400).expect("test character should be valid")
            ),
            ..DiskConfig::default()
        };

        let params = build_ak_disk_params(&config, 0);
        assert_eq!(
            params.friendly_name[YUMEDISK_FRIENDLY_NAME_MAX_CHARS - 1],
            0
        );
        assert_eq!(
            params.friendly_name[..YUMEDISK_FRIENDLY_NAME_MAX_CHARS - 1]
                .iter()
                .filter(|&&unit| unit != 0)
                .count(),
            YUMEDISK_FRIENDLY_NAME_MAX_CHARS - 2
        );
    }
}
