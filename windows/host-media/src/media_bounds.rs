//! Shared range and capacity arithmetic for the media implementations.
//!
//! Both the network and raw-file media accept arbitrary offsets and lengths.
//! These helpers keep the bounds check, the aligned capacity calculation and
//! the visible-length clamp in one place, using the same checked conversion
//! from `usize` to `u64`.

use backend_rust::BackendError;

/// Convert a request length into the byte offset space with a checked cast.
pub(crate) fn checked_length(length: usize) -> Option<u64> {
    u64::try_from(length).ok()
}

/// Return the exclusive end offset of a request, or `None` on overflow.
pub(crate) fn range_end(offset: u64, length: usize) -> Option<u64> {
    offset.checked_add(checked_length(length)?)
}

/// Reject requests that start outside the media or extend past its capacity.
pub(crate) fn validate_range(
    size_bytes: u64,
    offset: u64,
    length: usize,
) -> Result<(), BackendError> {
    let end = range_end(offset, length).ok_or(BackendError::InvalidParameter)?;
    if end > size_bytes {
        return Err(BackendError::InvalidParameter);
    }
    Ok(())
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
    let request_length = checked_length(request_length)?;
    if request_length == 0 || offset >= backed_size_bytes {
        return Some(0);
    }

    let visible = (backed_size_bytes - offset).min(request_length);
    usize::try_from(visible).ok()
}
