//! Shared range and capacity arithmetic for the media implementations.
//!
//! Both the network and raw-file media accept arbitrary offsets and lengths.
//! These helpers keep the bounds check, the aligned capacity calculation and
//! the visible-length clamp in one place, using the same checked conversion
//! from `usize` to `u64`.

use backend_rust::BackendError;

pub(crate) fn status_range(size: u64, offset: u64, length: usize) -> Result<(), byteio::Status> {
    let length = u64::try_from(length).map_err(|_| byteio::Status::OutOfRange)?;
    byteio::validate_range(size, offset, length)
}

/// Reject requests that start outside the media or extend past its capacity.
pub(crate) fn validate_range(
    size_bytes: u64,
    offset: u64,
    length: usize,
) -> Result<(), BackendError> {
    status_range(size_bytes, offset, length).map_err(|_| BackendError::InvalidParameter)
}

/// Round a byte capacity up to the next alignment boundary.
pub(crate) fn align_up_capacity_bytes(size_bytes: u64, alignment_bytes: u64) -> Option<u64> {
    if alignment_bytes == 0 || size_bytes == 0 {
        return Some(size_bytes);
    }

    let remainder = size_bytes % alignment_bytes;
    if remainder == 0 {
        return Some(size_bytes);
    }

    size_bytes.checked_add(alignment_bytes - remainder)
}

/// Clamp a request to the bytes that are actually backed by the source.
///
/// Requests that start at or past the source boundary are fully synthetic and
/// return `Some(0)`; the caller zero-fills or drops the request.
pub(crate) fn visible_backed_length(
    backed_size_bytes: u64,
    offset: u64,
    request_length: usize,
) -> Option<usize> {
    let visible = backed_size_bytes
        .saturating_sub(offset)
        .min(u64::try_from(request_length).ok()?);
    usize::try_from(visible).ok()
}
