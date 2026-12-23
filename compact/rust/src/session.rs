//! Thread-safe, shareable compact session handle.
//!
//! The handle owns the current cache/compression switches, derives the
//! advertised version set from them, and owns a small pool of reusable codec
//! contexts. Configuration updates only affect later advertisements; explicit
//! encode/decode calls keep working for every supported version.

use std::sync::atomic::{AtomicU8, Ordering};
use std::sync::{Mutex, MutexGuard};

use crate::error::Result;
use crate::wire::{SUPPORTED_VERSIONS, VERSION_RAW, VERSION_V2};
use crate::zstd::ZstdContext;

const CACHE_ENABLED_BIT: u8 = 1 << 0;
const COMPRESSION_ENABLED_BIT: u8 = 1 << 1;
const MAX_IDLE_CONTEXTS: usize = 8;

/// Shareable compact codec and negotiation profile.
///
/// All encode/decode methods take `&self`, so the same handle can be updated
/// by the application and injected into concurrent workers.
pub struct CompactSession {
    switches: AtomicU8,
    pool: Mutex<Vec<ZstdContext>>,
}

impl CompactSession {
    /// Create a session from the application's cache and compression
    /// switches. Contexts are created lazily and pooled per worker.
    pub fn new(cache_enabled: bool, compression_enabled: bool) -> Self {
        Self {
            switches: AtomicU8::new(encode_switches(cache_enabled, compression_enabled)),
            pool: Mutex::new(Vec::new()),
        }
    }

    /// Current cache switch.
    pub fn cache_enabled(&self) -> bool {
        self.switches.load(Ordering::SeqCst) & CACHE_ENABLED_BIT != 0
    }

    /// Current compression switch.
    pub fn compression_enabled(&self) -> bool {
        self.switches.load(Ordering::SeqCst) & COMPRESSION_ENABLED_BIT != 0
    }

    /// Update the cache switch. Only later advertisements/negotiations see it.
    pub fn set_cache_enabled(&self, enabled: bool) {
        self.update_bits(CACHE_ENABLED_BIT, enabled);
    }

    /// Update the compression switch. Only later advertisements/negotiations
    /// see it.
    pub fn set_compression_enabled(&self, enabled: bool) {
        self.update_bits(COMPRESSION_ENABLED_BIT, enabled);
    }

    /// Version set this session currently advertises for negotiation.
    ///
    /// Compression off: `{0}`. Compression on with cache off: `{0, 1, 2}`.
    /// Compression on with cache on: `{0, 1, 2, 3}`.
    pub fn advertised_versions(&self) -> Vec<u16> {
        advertised_versions(self.switches.load(Ordering::SeqCst))
    }

    pub(crate) fn with_context<T>(
        &self,
        operation: impl FnOnce(&mut ZstdContext) -> Result<T>,
    ) -> Result<T> {
        let pooled = self.lock_pool().pop();
        let mut context = match pooled {
            Some(context) => context,
            None => ZstdContext::new()?,
        };
        let result = operation(&mut context);
        let mut pool = self.lock_pool();
        if pool.len() < MAX_IDLE_CONTEXTS {
            pool.push(context);
        }
        result
    }

    fn update_bits(&self, bit: u8, enabled: bool) {
        if enabled {
            self.switches.fetch_or(bit, Ordering::SeqCst);
        } else {
            self.switches.fetch_and(!bit, Ordering::SeqCst);
        }
    }

    fn lock_pool(&self) -> MutexGuard<'_, Vec<ZstdContext>> {
        self.pool
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner())
    }
}

fn advertised_versions(switches: u8) -> Vec<u16> {
    if switches & COMPRESSION_ENABLED_BIT == 0 {
        return vec![VERSION_RAW];
    }
    let cache = switches & CACHE_ENABLED_BIT != 0;
    let mut versions = Vec::with_capacity(1 + SUPPORTED_VERSIONS.len());
    versions.push(VERSION_RAW);
    versions.extend(
        SUPPORTED_VERSIONS
            .into_iter()
            .filter(|&version| cache || version <= VERSION_V2),
    );
    versions
}

fn encode_switches(cache_enabled: bool, compression_enabled: bool) -> u8 {
    (if cache_enabled { CACHE_ENABLED_BIT } else { 0 })
        | (if compression_enabled {
            COMPRESSION_ENABLED_BIT
        } else {
            0
        })
}

impl std::fmt::Debug for CompactSession {
    fn fmt(&self, formatter: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        let switches = self.switches.load(Ordering::SeqCst);
        formatter
            .debug_struct("CompactSession")
            .field("cache_enabled", &(switches & CACHE_ENABLED_BIT != 0))
            .field(
                "compression_enabled",
                &(switches & COMPRESSION_ENABLED_BIT != 0),
            )
            .field("advertised_versions", &advertised_versions(switches))
            .finish()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::{CODEC_RAW, CODEC_SOLID_BYTE, VERSION_V1};

    #[test]
    fn raw_solid_and_invalid_inputs_do_not_acquire_zstd() {
        let session = CompactSession::new(true, true);
        for (version, input, code) in [
            (VERSION_V1, vec![1, 2], CODEC_RAW),
            (VERSION_V2, vec![1, 2, 3, 4], CODEC_RAW),
            (VERSION_V2, vec![7; 4096], CODEC_SOLID_BYTE),
        ] {
            let (actual, body) = session.encode(version, &input, Some(2.0)).unwrap();
            assert_eq!(actual, code);
            assert_eq!(
                session.decode(version, code, &body, input.len()).unwrap(),
                input
            );
        }
        assert!(session.decode(VERSION_V1, 4, &[], 1).is_err());
        assert!(session.encode(VERSION_RAW, &[1], None).is_err());
        assert!(session.lock_pool().is_empty());
    }
}
