use std::path::PathBuf;

use backend_rust::DEFAULT_SECTOR_SIZE;

use crate::cli::local::RawFileMedia;
use crate::cli::local::RawFileMediaError;

use super::types::AppResult;

pub(super) fn mib_to_bytes(size_mib: u64) -> AppResult<u64> {
    if size_mib == 0 {
        return Err("disk size mib must be > 0".to_string());
    }
    size_mib
        .checked_mul(1024 * 1024)
        .ok_or_else(|| "disk-size-overflow".to_string())
}

pub(super) fn open_raw_file_media(
    file_path: &str,
    force_read_only: bool,
) -> AppResult<RawFileMedia> {
    let path = PathBuf::from(file_path);
    if !path.is_file() {
        return Err(format!(
            "file path must point to an existing file: {}",
            file_path
        ));
    }

    RawFileMedia::open(&path, force_read_only, DEFAULT_SECTOR_SIZE)
        .map_err(|error| map_raw_file_media_error(error, file_path))
}

fn map_raw_file_media_error(error: RawFileMediaError, file_path: &str) -> String {
    match error {
        RawFileMediaError::OpenFailed {
            read_write,
            read_only,
        } => format!(
            "open raw file failed: {} | read_write={} | read_only={}",
            file_path, read_write, read_only
        ),
        RawFileMediaError::MetadataFailed(io_error) => {
            format!(
                "read raw file metadata failed: {} | {}",
                file_path, io_error
            )
        }
        RawFileMediaError::NoUsableCapacity { actual_size_bytes } => format!(
            "raw file must not be empty: {} | actual_bytes={}",
            file_path, actual_size_bytes
        ),
    }
}
