//! Per-region backoff for experimental selection.
use super::{PayloadClass, Profile, select};
use crate::wire::{CODEC_RAW, CODEC_SOLID_BYTE, CODEC_ZSTD1, meets_savings_floor};
use std::collections::HashMap;

/// One LBA region is 1 MiB.
pub const REGION_BYTES: u64 = 1 << 20;
/// Maximum skipped trial compressions after consecutive failures.
pub const BACKOFF_CAP: u32 = 128;

const TABLE_MIN_WORDS: usize = 32;
const TABLE_MAX_DELTAS: usize = 256;
const MIN_PROBE_LEN: usize = 1024;

#[derive(Debug, Clone, Copy, Default)]
struct RegionState {
    skip_left: u32,
    next_skip: u32,
}

/// Per-disk regional trial-compression backoff.
#[derive(Debug, Default)]
pub struct RegionPolicy {
    regions: HashMap<u64, RegionState>,
}

impl RegionPolicy {
    pub fn new() -> Self {
        Self::default()
    }

    pub fn skip_left(&self, offset: u64) -> u32 {
        self.regions
            .get(&(offset / REGION_BYTES))
            .map_or(0, |state| state.skip_left)
    }

    /// Select this window's code. `encode` is called at most once.
    pub fn select_with(
        &mut self,
        offset: u64,
        input: &[u8],
        profile: Profile,
        encode: impl FnOnce(u8, &[u8]) -> usize,
    ) -> u8 {
        if input.is_empty() {
            return CODEC_RAW;
        }
        let class = crate::policy::classify(input);
        let region = offset / REGION_BYTES;
        if class == PayloadClass::SolidByte {
            self.regions.remove(&region);
            return CODEC_SOLID_BYTE;
        }
        if input.len() < MIN_PROBE_LEN {
            return CODEC_RAW;
        }

        let table = looks_like_table(input);
        if !table && self.consume_skip(region) {
            return CODEC_RAW;
        }

        let code = if class == PayloadClass::Incompressible {
            CODEC_ZSTD1
        } else {
            select(class, input.len(), profile)
        };
        if matches!(code, CODEC_RAW | CODEC_SOLID_BYTE) {
            return code;
        }
        let encoded_len = encode(code, input);
        if meets_savings_floor(input.len(), encoded_len) {
            self.regions.remove(&region);
            return code;
        }
        if !table {
            self.note_failure(region);
        }
        CODEC_RAW
    }

    fn consume_skip(&mut self, region: u64) -> bool {
        let Some(state) = self.regions.get_mut(&region) else {
            return false;
        };
        if state.skip_left == 0 {
            return false;
        }
        state.skip_left -= 1;
        true
    }

    fn note_failure(&mut self, region: u64) {
        let state = self.regions.entry(region).or_insert(RegionState {
            skip_left: 0,
            next_skip: 1,
        });
        let skip = state.next_skip;
        state.skip_left = skip;
        state.next_skip = (skip * 2).min(BACKOFF_CAP);
    }
}

/// Whether adjacent little-endian u32 deltas concentrate on one value (dense
/// FAT chains look like this).
pub fn looks_like_table(input: &[u8]) -> bool {
    let words = input.len() / 4;
    if words < TABLE_MIN_WORDS {
        return false;
    }
    let deltas_available = words - 1;
    let stride = if deltas_available > TABLE_MAX_DELTAS {
        deltas_available / TABLE_MAX_DELTAS
    } else {
        1
    };
    let mut counts: HashMap<u32, u32> = HashMap::new();
    let mut taken = 0u32;
    let mut index = 0usize;
    while index < deltas_available && (taken as usize) < TABLE_MAX_DELTAS {
        let position = index * 4;
        let left = u32::from_le_bytes([
            input[position],
            input[position + 1],
            input[position + 2],
            input[position + 3],
        ]);
        let right = u32::from_le_bytes([
            input[position + 4],
            input[position + 5],
            input[position + 6],
            input[position + 7],
        ]);
        *counts.entry(right.wrapping_sub(left)).or_insert(0) += 1;
        taken += 1;
        index += stride;
    }
    let mode = counts.values().copied().max().unwrap_or(0);
    mode * 2 >= taken
}
