use std::sync::atomic::Ordering;
use std::sync::{Arc, RwLock, RwLockReadGuard, TryLockError};
use std::thread;
use std::time::{Duration, Instant};

use super::model::DiskRuntime;
use super::{MEDIA_LEASE_WAIT, SLOT_BUFFER_POOL_MAX, STAGING_BACKLOG_WAIT};

/// Waits until staging has room for one more fragment. The wait is the write
/// path's backpressure: the miniport stops re-posting slots while commits are
/// behind instead of letting staged payloads pile up in memory.
///
/// The wait is re-checked at least every 100 ms so a writer parked here during
/// `close()` notices `closing` even when no commit will ever release the
/// backlog again.
pub(super) fn wait_for_staging_space(runtime: &RwLock<DiskRuntime>) {
    let (backlog, inner) = {
        let guard = runtime.read().expect("disk runtime poisoned");
        (Arc::clone(&guard.backlog), Arc::clone(&guard.inner))
    };
    let mut pending = backlog.pending.lock().expect("staging backlog poisoned");
    let deadline = Instant::now() + STAGING_BACKLOG_WAIT;
    while *pending >= backlog.limit {
        if inner.closing.load(Ordering::Acquire) {
            break;
        }
        let now = Instant::now();
        if now >= deadline {
            break;
        }
        let wait = (deadline - now).min(Duration::from_millis(100));
        let (guard, _) = backlog
            .changed
            .wait_timeout(pending, wait)
            .expect("staging backlog poisoned");
        pending = guard;
    }
}

/// Takes a pooled buffer of exactly `capacity` bytes, or allocates one. Slots
/// come in more than one size, so the pool is searched instead of popped: a
/// LIFO pop would drop a buffer of the wrong size on every mismatch.
pub(super) fn take_slot_buffer(pool: &mut Vec<Vec<u8>>, capacity: usize) -> Vec<u8> {
    take_slot_buffer_counted(pool, capacity).0
}

pub(super) fn take_slot_buffer_counted(
    pool: &mut Vec<Vec<u8>>,
    capacity: usize,
) -> (Vec<u8>, bool) {
    match pool.iter().position(|buffer| buffer.len() == capacity) {
        Some(index) => (pool.swap_remove(index), false),
        None => (vec![0u8; capacity], true),
    }
}

/// Takes the disk runtime read lock once no commit is copying into the media.
/// A commit takes the media instance out of the runtime and copies into it with
/// the lock released (see `commit_disk_runtime_staging`), so a read that ran in
/// that window would either find no media at all or tear the copy in progress.
pub(super) fn read_lock_when_media_is_ready(
    runtime: &RwLock<DiskRuntime>,
) -> RwLockReadGuard<'_, DiskRuntime> {
    let mut spins = 0u32;
    loop {
        let guard = runtime.read().expect("disk runtime poisoned");
        if !guard.media_copy_active.load(Ordering::Acquire) {
            return guard;
        }
        drop(guard);
        /* Yield first so a short copy costs a reader no timer tick; back off to
        sleeping after a while so a spinning read pool cannot starve the
        commit's write-lock acquisition that ends the window. */
        if spins < 64 {
            spins += 1;
            thread::yield_now();
        } else {
            thread::sleep(Duration::from_micros(50));
        }
    }
}

/// Waits out a commit that currently has the media instance out of the runtime.
/// Removal and detach need the instance itself, and `None` in the copy window
/// is only temporary.
///
/// The removal/release path has no deadline: a commit that took the media out
/// must eventually put it back or finish the teardown itself, and timing out
/// would hand the caller an `Ok(None)` that looks like "already gone" while the
/// media is still in use. Matching the release no-return rule, this blocks
/// until `media_copy_active` clears.
pub(super) fn wait_for_media_instance(runtime: &RwLock<DiskRuntime>) {
    loop {
        if !runtime
            .read()
            .expect("disk runtime poisoned")
            .media_copy_active
            .load(Ordering::Acquire)
        {
            return;
        }
        thread::sleep(Duration::from_micros(50));
    }
}

/// Waits for handed-out direct write targets to come back before the media is
/// adopted from and released. `close` refuses new targets through `closing`, so
/// once this returns no miniport copy can still be writing media memory while
/// the host adopts staged records into it or drops it.
///
/// Like [`wait_for_media_instance`], this has no deadline: release may hang and
/// the direct-write count must reach zero before the media can be adopted or
/// freed. There is deliberately no timeout fallback.
pub(super) fn wait_for_direct_write_targets(runtime: &RwLock<DiskRuntime>) {
    loop {
        if runtime
            .read()
            .expect("disk runtime poisoned")
            .direct_writes
            .load(Ordering::SeqCst)
            == 0
        {
            return;
        }
        thread::sleep(Duration::from_micros(50));
    }
}

/// One shared-media lease covering the copy inside `read_locked`.
///
/// `host_write_target` hands the miniport a raw media address and holds
/// `direct_writes` until the microport has copied the payload. A read that
/// copies through `read_locked` must therefore hold `media_readers` for the
/// duration of that copy, or the two copies can touch the same bytes at once.
/// The lease is dropped as soon as the copy returns; the bytes never leave the
/// host process, unlike `host_read_source` leases which live until the ack
/// batch is posted.
pub(super) struct MediaReadLease<'a> {
    runtime: &'a RwLock<DiskRuntime>,
}

impl Drop for MediaReadLease<'_> {
    fn drop(&mut self) {
        let guard = self.runtime.read().expect("disk runtime poisoned");
        let _ = guard.media_readers.try_update(
            Ordering::AcqRel,
            Ordering::Acquire,
            |count| Some(count.saturating_sub(1)),
        );
    }
}

/// Takes one `media_readers` lease, waiting out a direct write that is
/// currently copying into the media. Returns `None` when the wait budget runs
/// out; the caller then fails the read instead of copying bytes the miniport
/// may still be writing.
pub(super) fn acquire_media_read_lease(
    runtime: &RwLock<DiskRuntime>,
) -> Option<MediaReadLease<'_>> {
    let deadline = Instant::now() + MEDIA_LEASE_WAIT;
    let mut spins = 0u32;
    loop {
        let guard = read_lock_when_media_is_ready(runtime);
        /* SeqCst on the add and the load, mirroring `host_write_target`: this is
        the same two-counter handshake, so the reader and the writer cannot both
        observe zero. */
        guard.media_readers.fetch_add(1, Ordering::SeqCst);
        if guard.direct_writes.load(Ordering::SeqCst) == 0 {
            drop(guard);
            return Some(MediaReadLease { runtime });
        }
        guard.media_readers.fetch_sub(1, Ordering::AcqRel);
        drop(guard);

        let now = Instant::now();
        if now >= deadline {
            return None;
        }
        /* Same back-off as the commit path: spin through the short copy
        windows, then sleep so a stuck writer cannot pin a CPU. */
        if spins < 64 {
            spins += 1;
            core::hint::spin_loop();
            thread::yield_now();
        } else {
            thread::sleep(Duration::from_micros(50));
        }
    }
}

pub(super) fn commit_disk_runtime_staging(
    runtime: &Arc<RwLock<DiskRuntime>>,
    event_id: u64,
) -> bool {
    /* 借出去的媒体地址在提交者线程上被驱动直接拷贝，那段拷贝不在读锁内。
    所以提交要么等租约归零，要么放弃这次提交（拒绝写比让读看到撕裂的数据好）。
    这里用 try_write 而不是 write：还租约的一方也要拿读锁，若本线程占着写锁
    等它，就成了死锁。拿到写锁时计数仍为 0 才说明此刻没有在途的媒体指针——
    新租约只能在读锁下产生，而写锁把读锁挡在外面。

    租约归零之后，媒体实例跟着记录一起被取出来，1 MiB 到媒体的拷贝放到锁外：
    拷贝期间 `media_copy_active` 让新的读在锁外等，写槽的暂存、读的其它记账
    都不再和这段拷贝抢同一把锁。 */
    let deadline = Instant::now() + MEDIA_LEASE_WAIT;
    /* 先空转一小段：提交线程是唯一的，staging 线程又一直在拿读锁，50 µs 的
    睡眠轮询会把每笔提交拖到 ~140 µs，吞吐就卡在 ~7k/s。写锁只被短时间
    持有，空转几个调度片就能拿到；长时间拿不到再退回睡眠省 CPU。 */
    let spin_deadline = Instant::now() + Duration::from_micros(200);
    let (media, record, disk_size_bytes) = loop {
        match runtime.try_write() {
            Ok(mut guard) => {
                if guard.media_readers.load(Ordering::Acquire) == 0 {
                    let Some(media) = guard.media.instance.take() else {
                        return false;
                    };
                    guard.media_copy_active.store(true, Ordering::Release);
                    let record = guard.staging.take_record_locked(event_id);
                    let disk_size_bytes = guard.metadata.disk_size_bytes;
                    break (media, record, disk_size_bytes);
                }
            }
            Err(TryLockError::WouldBlock) => {}
            Err(TryLockError::Poisoned(_)) => panic!("disk runtime poisoned"),
        }

        let now = Instant::now();
        if now >= deadline {
            return false;
        }
        if now < spin_deadline {
            core::hint::spin_loop();
            thread::yield_now();
        } else {
            thread::sleep(Duration::from_micros(50));
        }
    };
    let mut commit_ok = true;
    if let Some(record) = record.as_ref() {
        for fragment in record.fragments.values() {
            let payload = fragment.payload();
            let end_offset = fragment
                .disk_offset_bytes
                .saturating_add(payload.len() as u64);
            if end_offset < fragment.disk_offset_bytes || end_offset > disk_size_bytes {
                commit_ok = false;
                break;
            }

            if !payload.is_empty()
                && media
                    .write_locked(fragment.disk_offset_bytes, payload)
                    .is_err()
            {
                commit_ok = false;
                break;
            }
        }
    }

    {
        let mut runtime_guard = runtime.write().expect("disk runtime poisoned");
        runtime_guard.media.instance = Some(media);
        runtime_guard
            .media_copy_active
            .store(false, Ordering::Release);
        match (commit_ok, record) {
            (true, Some(record)) => recycle_slot_buffers_locked(&mut runtime_guard, record),
            (false, Some(record)) => {
                runtime_guard.staging.put_record_locked(event_id, record);
            }
            _ => {}
        }
    }
    commit_ok
}

/// The slot buffers are the staging records, so a write only releases its 1 MiB
/// allocation once the media copy is done with it. Handing them back to the pool
/// keeps the next write from allocating a fresh one; the pool is capped so a
/// burst's peak does not stay resident after it drains.
pub(super) fn recycle_slot_buffers_locked(
    runtime_guard: &mut DiskRuntime,
    record: crate::staging::StagedWriteRecord,
) {
    let recycled = record.fragments.len();
    {
        let mut pool = runtime_guard
            .slot_buffers
            .lock()
            .expect("slot buffers poisoned");
        for fragment in record.fragments.into_values() {
            if pool.len() < SLOT_BUFFER_POOL_MAX {
                pool.push(fragment.buffer);
            }
        }
    }

    release_backlog_locked(runtime_guard, recycled);
}

/// Drops `released` fragments from the backlog count and wakes that many
/// writers waiting for room. Used both when a commit recycles its record and
/// when an eject hands the staged records to the media: in the second case the
/// slot buffers leave with the records, so only the count is released.
pub(super) fn release_backlog_locked(runtime_guard: &mut DiskRuntime, released: usize) {
    if released == 0 {
        return;
    }

    let backlog = Arc::clone(&runtime_guard.backlog);
    let mut pending = backlog.pending.lock().expect("staging backlog poisoned");
    *pending = pending.saturating_sub(released);
    drop(pending);
    /* One freed fragment admits one stage_write; waking every waiter would
    send the others straight back to sleep. */
    for _ in 0..released {
        backlog.changed.notify_one();
    }
}

pub(super) fn reject_disk_runtime_staging(runtime: &Arc<RwLock<DiskRuntime>>, event_id: u64) {
    let mut runtime_guard = runtime.write().expect("disk runtime poisoned");
    if let Some(record) = runtime_guard.staging.take_record_locked(event_id) {
        recycle_slot_buffers_locked(&mut runtime_guard, record);
    }
}
