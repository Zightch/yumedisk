//! C-callable cache component entry. The entry only manages the instance and
//! gives out a standard ByteIO descriptor; all data operations go through the
//! ByteIO ABI.

use std::collections::BTreeMap;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex, OnceLock};
use std::time::Duration;

use byteio::{ByteIo, ImportedByteIo, RawByteIo, Status, export_byteio, release_byteio};

use crate::{Cache, CacheConfig};

const CACHE_ABI_VERSION: u32 = 1;

#[repr(C)]
pub struct yumedisk_cache {
    _private: [u8; 0],
}

#[repr(C)]
pub struct CacheConfigC {
    abi_version: u32,
    struct_size: u32,
    block_size_bytes: u32,
    flush_io_parallelism: u32,
    fifo_capacity_blocks: u64,
    lru_capacity_blocks: u64,
    dirty_scan_interval_ms: u64,
    flush_merge_ttl_ms: u64,
    flush_pending_limit_bytes: u64,
    flush_batch_max_bytes: u64,
    readahead_bytes: u32,
    large_read_bypass_bytes: u32,
    large_write_bypass_bytes: u32,
    reserved: u32,
}

const _: () = {
    assert!(std::mem::size_of::<CacheConfigC>() == 80);
    assert!(std::mem::offset_of!(CacheConfigC, abi_version) == 0);
    assert!(std::mem::offset_of!(CacheConfigC, struct_size) == 4);
    assert!(std::mem::offset_of!(CacheConfigC, block_size_bytes) == 8);
    assert!(std::mem::offset_of!(CacheConfigC, flush_io_parallelism) == 12);
    assert!(std::mem::offset_of!(CacheConfigC, fifo_capacity_blocks) == 16);
    assert!(std::mem::offset_of!(CacheConfigC, lru_capacity_blocks) == 24);
    assert!(std::mem::offset_of!(CacheConfigC, dirty_scan_interval_ms) == 32);
    assert!(std::mem::offset_of!(CacheConfigC, flush_merge_ttl_ms) == 40);
    assert!(std::mem::offset_of!(CacheConfigC, flush_pending_limit_bytes) == 48);
    assert!(std::mem::offset_of!(CacheConfigC, flush_batch_max_bytes) == 56);
    assert!(std::mem::offset_of!(CacheConfigC, readahead_bytes) == 64);
    assert!(std::mem::offset_of!(CacheConfigC, large_read_bypass_bytes) == 68);
    assert!(std::mem::offset_of!(CacheConfigC, large_write_bypass_bytes) == 72);
    assert!(std::mem::offset_of!(CacheConfigC, reserved) == 76);
};

fn default_config_c() -> CacheConfigC {
    let config = CacheConfig::default();
    CacheConfigC {
        abi_version: CACHE_ABI_VERSION,
        struct_size: std::mem::size_of::<CacheConfigC>() as u32,
        block_size_bytes: config.block_size_bytes,
        flush_io_parallelism: config.flush_io_parallelism as u32,
        fifo_capacity_blocks: config.fifo_capacity_blocks as u64,
        lru_capacity_blocks: config.lru_capacity_blocks as u64,
        dirty_scan_interval_ms: config.dirty_scan_interval.as_millis() as u64,
        flush_merge_ttl_ms: config.flush_merge_ttl.as_millis() as u64,
        flush_pending_limit_bytes: config.flush_pending_limit_bytes as u64,
        flush_batch_max_bytes: config.flush_batch_max_bytes as u64,
        readahead_bytes: config.readahead_bytes,
        large_read_bypass_bytes: config.large_read_bypass_bytes,
        large_write_bypass_bytes: config.large_write_bypass_bytes,
        reserved: 0,
    }
}

fn config_from_c(config: &CacheConfigC) -> Result<CacheConfig, Status> {
    if config.abi_version != CACHE_ABI_VERSION
        || config.struct_size != std::mem::size_of::<CacheConfigC>() as u32
        || config.reserved != 0
    {
        return Err(Status::InvalidArgument);
    }
    let to_usize = |value: u64| usize::try_from(value).map_err(|_| Status::InvalidArgument);
    CacheConfig {
        fifo_capacity_blocks: to_usize(config.fifo_capacity_blocks)?,
        lru_capacity_blocks: to_usize(config.lru_capacity_blocks)?,
        block_size_bytes: config.block_size_bytes,
        dirty_scan_interval: Duration::from_millis(config.dirty_scan_interval_ms),
        flush_io_parallelism: config.flush_io_parallelism as usize,
        flush_merge_ttl: Duration::from_millis(config.flush_merge_ttl_ms),
        flush_pending_limit_bytes: to_usize(config.flush_pending_limit_bytes)?,
        flush_batch_max_bytes: to_usize(config.flush_batch_max_bytes)?,
        readahead_bytes: config.readahead_bytes,
        large_read_bypass_bytes: config.large_read_bypass_bytes,
        large_write_bypass_bytes: config.large_write_bypass_bytes,
    }
    .normalized()
    .map_err(|_| Status::InvalidArgument)
}

struct CacheInstance {
    cache: Arc<Cache<ImportedByteIo>>,
    byteio_raw: usize,
    stopped: AtomicBool,
}

fn registry() -> &'static Mutex<BTreeMap<usize, Arc<CacheInstance>>> {
    static REGISTRY: OnceLock<Mutex<BTreeMap<usize, Arc<CacheInstance>>>> = OnceLock::new();
    REGISTRY.get_or_init(|| Mutex::new(BTreeMap::new()))
}

fn lookup(instance: *mut yumedisk_cache) -> Result<Arc<CacheInstance>, Status> {
    if instance.is_null() {
        return Err(Status::InvalidArgument);
    }
    let key = instance as usize;
    registry()
        .lock()
        .unwrap_or_else(|e| e.into_inner())
        .get(&key)
        .cloned()
        .ok_or(Status::InvalidState)
}

fn validate_instance(instance: *mut yumedisk_cache) -> Result<Arc<CacheInstance>, Status> {
    let found = lookup(instance)?;
    if found.stopped.load(Ordering::Acquire) {
        return Err(Status::InvalidState);
    }
    Ok(found)
}

#[unsafe(no_mangle)]
pub extern "C" fn yumedisk_cache_config_default(out: *mut CacheConfigC) -> i32 {
    if out.is_null() {
        return Status::InvalidArgument as i32;
    }
    unsafe {
        *out = default_config_c();
    }
    Status::Ok as i32
}

#[unsafe(no_mangle)]
pub extern "C" fn yumedisk_cache_create(
    lower: *const RawByteIo,
    config: *const CacheConfigC,
    out_instance: *mut *mut yumedisk_cache,
) -> i32 {
    if out_instance.is_null() {
        return Status::InvalidArgument as i32;
    }
    unsafe {
        *out_instance = std::ptr::null_mut();
    }
    if config.is_null() {
        return Status::InvalidArgument as i32;
    }
    let config = match config_from_c(unsafe { &*config }) {
        Ok(config) => config,
        Err(status) => return status as i32,
    };
    let lower = match unsafe { ImportedByteIo::copy_from(lower) } {
        Ok(lower) => lower,
        Err(status) => return status as i32,
    };
    let cache = match Cache::new(config, lower) {
        Ok(cache) => Arc::new(cache),
        Err(_) => return Status::IoError as i32,
    };
    let byteio: Arc<dyn ByteIo> = cache.clone();
    let byteio_raw = export_byteio(byteio) as usize;
    let token = Box::into_raw(Box::new(0u8)) as usize;
    let instance = Arc::new(CacheInstance {
        cache,
        byteio_raw,
        stopped: AtomicBool::new(false),
    });
    registry()
        .lock()
        .unwrap_or_else(|e| e.into_inner())
        .insert(token, instance);
    unsafe {
        *out_instance = token as *mut yumedisk_cache;
    }
    Status::Ok as i32
}

#[unsafe(no_mangle)]
pub extern "C" fn yumedisk_cache_byteio(
    instance: *mut yumedisk_cache,
    out_io: *mut *mut RawByteIo,
) -> i32 {
    if out_io.is_null() {
        return Status::InvalidArgument as i32;
    }
    unsafe {
        *out_io = std::ptr::null_mut();
    }
    match validate_instance(instance) {
        Ok(found) => {
            unsafe {
                *out_io = found.byteio_raw as *mut RawByteIo;
            }
            Status::Ok as i32
        }
        Err(status) => status as i32,
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn yumedisk_cache_flush(instance: *mut yumedisk_cache, timeout_ms: u64) -> i32 {
    let found = match validate_instance(instance) {
        Ok(found) => found,
        Err(status) => return status as i32,
    };
    match found
        .cache
        .flush_all(Duration::from_millis(timeout_ms.min(60_000)))
    {
        Ok(()) => Status::Ok as i32,
        Err(status) => status as i32,
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn yumedisk_cache_is_dirty(instance: *mut yumedisk_cache) -> i32 {
    match validate_instance(instance) {
        Ok(found) => i32::from(found.cache.has_dirty_data()),
        Err(status) => -(status as i32),
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn yumedisk_cache_stop(instance: *mut yumedisk_cache) -> i32 {
    let found = match lookup(instance) {
        Ok(found) => found,
        Err(status) => return status as i32,
    };
    if found.stopped.swap(true, Ordering::AcqRel) {
        return Status::InvalidState as i32;
    }
    found.cache.stop();
    Status::Ok as i32
}

#[unsafe(no_mangle)]
pub extern "C" fn yumedisk_cache_destroy(instance: *mut yumedisk_cache) {
    if instance.is_null() {
        return;
    }
    let key = instance as usize;
    let found = registry()
        .lock()
        .unwrap_or_else(|e| e.into_inner())
        .remove(&key);
    if let Some(found) = found {
        found.cache.stop();
        unsafe {
            release_byteio(found.byteio_raw as *mut RawByteIo);
        }
        drop(found);
        unsafe {
            drop(Box::from_raw(key as *mut u8));
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::test_support::MemoryByteIo;

    #[test]
    fn component_create_rejects_invalid_handle_and_stop_invalidates_byteio() {
        let lower = MemoryByteIo::from_bytes(4096, vec![0u8; 4096]);
        let lower_ptr = export_byteio(Arc::new(lower));
        let mut config = default_config_c();
        let mut instance: *mut yumedisk_cache = std::ptr::null_mut();
        let mut out_io: *mut RawByteIo = std::ptr::null_mut();
        assert_eq!(
            yumedisk_cache_create(lower_ptr, &config, &mut instance),
            Status::Ok as i32
        );
        assert_eq!(
            yumedisk_cache_byteio(instance, &mut out_io),
            Status::Ok as i32
        );
        let imported = unsafe { ImportedByteIo::from_raw(out_io) }.unwrap();
        imported.write_at(0, b"abc").unwrap();
        assert_eq!(yumedisk_cache_is_dirty(instance), 1);
        assert_eq!(yumedisk_cache_flush(instance, 1000), Status::Ok as i32);
        assert_eq!(yumedisk_cache_is_dirty(instance), 0);
        assert_eq!(yumedisk_cache_stop(instance), Status::Ok as i32);
        assert_eq!(
            imported.read_at(0, &mut [0u8; 1]),
            Err(Status::InvalidState)
        );
        yumedisk_cache_destroy(instance);
        // Stale handle must be rejected without dereference.
        assert_eq!(
            yumedisk_cache_byteio(instance, &mut out_io),
            Status::InvalidState as i32
        );
        assert_eq!(yumedisk_cache_stop(instance), Status::InvalidState as i32);
        config.struct_size = 0;
        assert_eq!(
            yumedisk_cache_create(lower_ptr, &config, &mut instance),
            Status::InvalidArgument as i32
        );
        unsafe { release_byteio(lower_ptr) };
    }
}
