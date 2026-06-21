use std::ops::Range;

use crate::CacheError;

pub(crate) fn merge_covered_range(ranges: &mut Vec<Range<usize>>, new_range: Range<usize>) {
    ranges.push(new_range);
    ranges.sort_by_key(|range| range.start);
    let mut merged: Vec<Range<usize>> = Vec::with_capacity(ranges.len());
    for range in ranges.drain(..) {
        if let Some(last) = merged.last_mut() {
            if range.start <= last.end {
                if range.end > last.end {
                    last.end = range.end;
                }
                continue;
            }
        }
        merged.push(range);
    }
    *ranges = merged;
}

pub(crate) fn apply_patch(
    block: &mut [u8],
    range: Range<usize>,
    patch: &[u8],
) -> Result<(), CacheError> {
    if range.start > range.end || range.end > block.len() {
        return Err(CacheError::InvariantViolation(
            "pre_write patch range exceeds block bounds",
        ));
    }
    if patch.len() != range.end - range.start {
        return Err(CacheError::InvariantViolation(
            "pre_write patch data length does not match range",
        ));
    }
    block[range].copy_from_slice(patch);
    Ok(())
}

pub(crate) fn overlay_ranges(
    overlay: &[u8],
    ranges: &[Range<usize>],
    target: &mut [u8],
) -> Result<(), CacheError> {
    for range in ranges {
        if range.start > range.end || range.end > overlay.len() || range.end > target.len() {
            return Err(CacheError::InvariantViolation(
                "pre_write overlay range exceeds block bounds",
            ));
        }
        target[range.clone()].copy_from_slice(&overlay[range.clone()]);
    }
    Ok(())
}
