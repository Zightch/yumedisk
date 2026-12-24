use std::sync::Arc;
use std::thread;
use std::time::Duration;
use std::time::Instant;

use backend_rust::Media;
use backend_rust::RemovePolicy;

use super::eject;
use super::manager::spawn_round_thread;
use super::model::APP_KERNEL_DEVICE_BUSY;
use super::model::NT_STATUS_ALREADY_EXISTS;
use super::model::NT_STATUS_DELETE_PENDING;
use super::model::StagingDisposition;
use super::model::StartGate;
use super::model::TestKind;
use super::model::TestRun;
use super::model::WATCHDOG_INTERVAL;
use super::model::create_media;
use super::model::disk_config;

fn try_create(
    run: &TestRun,
    params: backend_rust::DiskParams,
    media: Arc<dyn Media>,
) -> Result<u32, (String, Arc<dyn Media>)> {
    /* 会话未打开/建盘错误统一走 SessionSlot 的共享建盘入口。 */
    run.context
        .create_disk(params, media)
        .map_err(|failure| (failure.code, failure.media))
}

fn is_hex_code(text: &str, code: u32) -> bool {
    text.eq_ignore_ascii_case(&format!("0x{code:08X}"))
}

fn is_retryable_create(kind: TestKind, text: &str) -> bool {
    if matches!(text, "no-free-devid" | "devid-already-exists") {
        return true;
    }
    if is_hex_code(text, APP_KERNEL_DEVICE_BUSY) || is_hex_code(text, NT_STATUS_ALREADY_EXISTS) {
        return true;
    }
    /* 系统移除的 DeviceRemoved 还没被应用消费时，同 devid 建盘按契约返回
    DELETE_PENDING；应用消费后即可重试。 */
    if kind == TestKind::SystemEject200 && is_hex_code(text, NT_STATUS_DELETE_PENDING) {
        return true;
    }
    kind == TestKind::CloseRemoveRace && matches!(text, "session-not-open" | "session-closing")
}

fn is_contended_create(text: &str) -> bool {
    text == "devid-already-exists"
        || is_hex_code(text, APP_KERNEL_DEVICE_BUSY)
        || is_hex_code(text, NT_STATUS_ALREADY_EXISTS)
}

fn is_retryable_remove(kind: TestKind, code: &str) -> bool {
    /* AK_STATUS_NOT_FOUND 表示句柄已被 sweep/close retire，盘已经不存在，
    不是可重试错误；BackendRust 会把它按成功清理。 */
    if code == format!("remove-failed(0x{APP_KERNEL_DEVICE_BUSY:08X})") || code == "disk-creating" {
        return true;
    }
    code == "session-closing" && kind == TestKind::CloseRemoveRace
}

fn backoff(retries: u64) {
    thread::sleep(Duration::from_millis(retries % 10 + 1));
}

/// Creates a disk, retrying only the classified transient errors. Returns
/// `None` when the run stopped or a fatal error was reported.
fn create_with_retry(
    run: &TestRun,
    device_id: Option<u32>,
    friendly_name: Option<&str>,
) -> Option<u32> {
    let media = match create_media(run.config.size_bytes) {
        Ok(media) => media,
        Err(error) => {
            run.counters
                .errors
                .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
            run.fail_and_dump(format!(
                "dense-memory-media size={} failed: {error}",
                run.config.size_bytes
            ));
            return None;
        }
    };
    let mut media = media;
    let mut retries = 0u64;
    loop {
        if run.is_stop() {
            return None;
        }
        run.counters
            .create_attempts
            .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
        match try_create(run, disk_config(device_id, friendly_name), media) {
            Ok(device_id) => {
                run.counters
                    .created
                    .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
                run.note_progress();
                return Some(device_id);
            }
            Err((error_text, returned)) => {
                media = returned;
                if is_retryable_create(run.config.kind, &error_text) {
                    run.counters
                        .create_retries
                        .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
                    run.note_error(format!("create-retry: {error_text}"));
                    backoff(retries);
                    retries = retries.saturating_add(1);
                    continue;
                }
                run.counters
                    .errors
                    .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
                run.fail_and_dump(format!(
                    "create devid={} failed: {error_text}",
                    device_id
                        .map(|device_id| device_id.to_string())
                        .unwrap_or_else(|| "auto".to_string())
                ));
                return None;
            }
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum RemoveOutcome {
    Removed,
    AlreadyGone,
}

/// Removes one disk, retrying classified transient errors. `respect_stop`
/// makes the helper abort when a test stop is requested; hold cleanup disables
/// that so disks are still released after stop.
fn remove_with_retry(
    run: &TestRun,
    device_id: u32,
    disposition: StagingDisposition,
    respect_stop: bool,
) -> Option<RemoveOutcome> {
    let mut retries = 0u64;
    loop {
        if respect_stop && run.is_stop() {
            return None;
        }
        run.counters
            .remove_attempts
            .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
        let result = match disposition {
            StagingDisposition::Adopt => run.context.remove_disk(device_id, RemovePolicy::Adopt),
            StagingDisposition::Discard => {
                run.context.remove_disk(device_id, RemovePolicy::Discard)
            }
        };
        match result {
            Ok(Some(media)) => {
                drop(media);
                run.counters
                    .removed
                    .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
                run.note_progress();
                return Some(RemoveOutcome::Removed);
            }
            Ok(None) => {
                run.counters
                    .remove_none
                    .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
                run.note_progress();
                return Some(RemoveOutcome::AlreadyGone);
            }
            Err(code) => {
                if is_retryable_remove(run.config.kind, &code) {
                    run.counters
                        .remove_retries
                        .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
                    run.note_error(format!("remove-retry: {code}"));
                    backoff(retries);
                    retries = retries.saturating_add(1);
                    continue;
                }
                run.counters
                    .errors
                    .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
                run.fail_and_dump(format!("remove devid={device_id} failed: {code}"));
                return None;
            }
        }
    }
}

fn remove_once_best_effort(run: &TestRun, device_id: u32, disposition: StagingDisposition) {
    let _ = match disposition {
        StagingDisposition::Adopt => run.context.remove_disk(device_id, RemovePolicy::Adopt),
        StagingDisposition::Discard => run.context.remove_disk(device_id, RemovePolicy::Discard),
    };
}

pub(super) fn run_concurrency_add_remove(run: &TestRun) {
    let rounds = run.config.rounds;
    let mut completed = 0u64;
    while !run.is_stop() && (rounds == 0 || completed < rounds) {
        let started = Instant::now();
        let Some(device_id) = create_with_retry(run, None, None) else {
            return;
        };
        if run.config.delay_ms > 0 {
            thread::sleep(Duration::from_millis(run.config.delay_ms));
        }
        if remove_with_retry(run, device_id, run.config.disposition, true).is_none() {
            return;
        }
        completed = completed.saturating_add(1);
        run.counters
            .rounds_completed
            .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
        run.record_latency(started.elapsed());
        run.note_progress();
    }
}

pub(super) fn run_normal_rounds(run: &TestRun) {
    let rounds = run.config.rounds;
    let device_id = run.config.device_id;
    let mut completed = 0u64;
    while !run.is_stop() && (rounds == 0 || completed < rounds) {
        let started = Instant::now();
        let Some(device_id) = create_with_retry(run, device_id, None) else {
            return;
        };
        if remove_with_retry(run, device_id, StagingDisposition::Adopt, true).is_none() {
            return;
        }
        completed = completed.saturating_add(1);
        run.counters
            .rounds_completed
            .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
        run.record_latency(started.elapsed());
        run.note_progress();
    }
}

pub(super) fn run_session_close_rounds(run: &TestRun) {
    let rounds = run.config.rounds;
    let mut completed = 0u64;
    while !run.is_stop() && (rounds == 0 || completed < rounds) {
        let started = Instant::now();
        let Some(_device_id) = create_with_retry(run, None, None) else {
            return;
        };
        run.context.close();
        if !reopen_after_close(run) {
            return;
        }
        let disks = run.context.snapshot_disks();
        if !disks.is_empty() {
            run.counters
                .errors
                .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
            run.fail_and_dump(format!(
                "session-close left {} managed disk(s): {}",
                disks.len(),
                disks
                    .iter()
                    .map(|disk| format!("{}:{}", disk.device_id, disk.lifecycle_text))
                    .collect::<Vec<_>>()
                    .join(",")
            ));
            return;
        }
        completed = completed.saturating_add(1);
        run.counters
            .rounds_completed
            .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
        run.record_latency(started.elapsed());
        run.note_progress();
    }
}

pub(super) fn run_system_eject_rounds(run: &TestRun) {
    let rounds = run.config.rounds;
    let mut completed = 0u64;
    while !run.is_stop() && (rounds == 0 || completed < rounds) {
        let started = Instant::now();
        /* 上一轮的系统移除可能还留着旧 PnP 节点；同一 devid 复用时先等它消失，
        否则本轮会找到旧 PDO 并收到 CHECK CONDITION。 */
        if !eject::wait_no_yume_drive(Duration::from_secs(15)) {
            run.counters
                .errors
                .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
            run.fail_and_dump(
                "system-eject: previous YumeDisk device did not disappear in 15s".to_string(),
            );
            return;
        }
        let name = format!("ydeject-{completed}");
        /* 不连续复用同一 devid：端口对旧 unit 的系统移除可能在应用已经建好
        新盘之后才送到，按 devid 号会把新盘当成旧实例拆掉。真实宿主也应
        避免刚被系统移除的 devid 立刻复用。 */
        let device_id = 1 + (completed % 8) as u32;
        if create_with_retry(run, Some(device_id), Some(&name)).is_none() {
            return;
        }
        let drive = match eject::find_yume_drive(Duration::from_secs(15)) {
            Ok(drive) => drive,
            Err(error) => {
                run.counters
                    .errors
                    .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
                run.fail_and_dump(format!("system-eject devid={device_id}: {error}"));
                return;
            }
        };
        if let Err(error) = eject::eject_drive(drive) {
            run.counters
                .errors
                .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
            run.fail_and_dump(format!(
                "system-eject devid={device_id} drive={drive}: {error}"
            ));
            return;
        }
        /* 系统移除后本地 runtime 还要收尾：AkRemoveDisk 拿到 NOT_FOUND 也算
        “已移除”，BackendRust 会释放 media。 */
        if remove_with_retry(run, device_id, run.config.disposition, true).is_none() {
            return;
        }
        /* 应用侧已经收尾，但系统 PnP 节点可能还没消失；等它退出再进入下一轮。 */
        if !eject::wait_no_yume_drive(Duration::from_secs(15)) {
            run.counters
                .errors
                .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
            run.fail_and_dump(format!(
                "system-eject devid={device_id}: device did not disappear in 15s"
            ));
            return;
        }
        completed = completed.saturating_add(1);
        run.counters
            .rounds_completed
            .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
        run.record_latency(started.elapsed());
        run.note_progress();
    }
}

fn reopen_after_close(run: &TestRun) -> bool {
    let deadline = Instant::now() + Duration::from_secs(10);
    let mut retries = 0u64;
    loop {
        if run.context.open().is_ok() {
            return true;
        }
        run.counters
            .open_failures
            .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
        if Instant::now() >= deadline {
            run.counters
                .errors
                .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
            run.fail_and_dump("session open did not recover after close".to_string());
            return false;
        }
        backoff(retries);
        retries = retries.saturating_add(1);
    }
}

pub(super) fn run_create_race(run: &Arc<TestRun>) {
    let threads = run.config.threads;
    let device_id = run.config.device_id.unwrap_or(1);
    let mut round = 0u64;
    while !run.is_stop() && (run.config.rounds == 0 || round < run.config.rounds) {
        let before_created = run
            .counters
            .created
            .load(std::sync::atomic::Ordering::Relaxed);
        let gate = Arc::new(StartGate::new(threads));
        let mut handles = Vec::with_capacity(threads);
        for index in 0..threads {
            let thread_gate = Arc::clone(&gate);
            match spawn_round_thread(run, format!("test-create-race-{index}"), move |run| {
                if !thread_gate.mark_ready_and_wait() {
                    return;
                }
                if run.is_stop() {
                    return;
                }
                create_once(&run, device_id);
            }) {
                Ok(handle) => handles.push(handle),
                Err(error) => {
                    gate.abort();
                    run.fail_and_dump(error);
                    break;
                }
            }
        }
        for handle in handles {
            let _ = handle.join();
        }
        if run.is_stop() {
            break;
        }
        let winners = run
            .counters
            .created
            .load(std::sync::atomic::Ordering::Relaxed)
            .saturating_sub(before_created);
        if winners != 1 {
            run.counters
                .errors
                .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
            run.fail_and_dump(format!(
                "create-race round {round}: {winners} winners for devid={device_id} (expected 1)"
            ));
            break;
        }
        if remove_with_retry(run, device_id, StagingDisposition::Adopt, true).is_none() {
            break;
        }
        round = round.saturating_add(1);
        run.counters
            .rounds_completed
            .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
        run.note_progress();
    }
}

fn create_once(run: &TestRun, device_id: u32) {
    let media = match create_media(run.config.size_bytes) {
        Ok(media) => media,
        Err(error) => {
            run.counters
                .errors
                .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
            run.fail_and_dump(format!(
                "dense-memory-media size={} failed: {error}",
                run.config.size_bytes
            ));
            return;
        }
    };
    run.counters
        .create_attempts
        .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
    match try_create(run, disk_config(Some(device_id), None), media) {
        Ok(_device_id) => {
            run.counters
                .created
                .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
            run.note_progress();
        }
        Err((error_text, returned)) => {
            drop(returned);
            if is_contended_create(&error_text) {
                run.counters
                    .create_contended
                    .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
                run.note_error(format!("create-contended: {error_text}"));
            } else {
                run.counters
                    .errors
                    .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
                run.fail_and_dump(format!("create devid={device_id} failed: {error_text}"));
            }
        }
    }
}

pub(super) fn run_remove_race(run: &Arc<TestRun>) {
    let threads = run.config.threads;
    let mut round = 0u64;
    while !run.is_stop() && (run.config.rounds == 0 || round < run.config.rounds) {
        let Some(device_id) = create_with_retry(run, None, None) else {
            return;
        };
        let before_removed = run
            .counters
            .removed
            .load(std::sync::atomic::Ordering::Relaxed);
        let before_none = run
            .counters
            .remove_none
            .load(std::sync::atomic::Ordering::Relaxed);
        let gate = Arc::new(StartGate::new(threads));
        let mut handles = Vec::with_capacity(threads);
        for index in 0..threads {
            let thread_gate = Arc::clone(&gate);
            match spawn_round_thread(run, format!("test-remove-race-{index}"), move |run| {
                if !thread_gate.mark_ready_and_wait() {
                    return;
                }
                if run.is_stop() {
                    return;
                }
                let _ = remove_with_retry(&run, device_id, StagingDisposition::Adopt, true);
            }) {
                Ok(handle) => handles.push(handle),
                Err(error) => {
                    gate.abort();
                    run.fail_and_dump(error);
                    break;
                }
            }
        }
        for handle in handles {
            let _ = handle.join();
        }
        if run.is_stop() {
            break;
        }
        let removed = run
            .counters
            .removed
            .load(std::sync::atomic::Ordering::Relaxed)
            .saturating_sub(before_removed);
        let already_gone = run
            .counters
            .remove_none
            .load(std::sync::atomic::Ordering::Relaxed)
            .saturating_sub(before_none);
        if removed != 1 || removed + already_gone != threads as u64 {
            run.counters
                .errors
                .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
            run.fail_and_dump(format!(
                "remove-race round {round}: removed={removed} already_gone={already_gone} threads={threads} (expected 1 Ok(Some) and {} Ok(None))",
                threads.saturating_sub(1)
            ));
            break;
        }
        round = round.saturating_add(1);
        run.counters
            .rounds_completed
            .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
        run.note_progress();
    }
}

pub(super) fn run_close_remove_lifecycle(run: &TestRun) {
    let rounds = run.config.rounds;
    let mut completed = 0u64;
    while !run.is_stop() {
        if rounds != 0 && completed >= rounds {
            run.request_stop();
            return;
        }
        run.context.close();
        if !reopen_after_close(run) {
            return;
        }
        completed = completed.saturating_add(1);
        run.counters
            .rounds_completed
            .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
        run.note_progress();
        thread::sleep(Duration::from_millis(1));
    }
}

pub(super) fn run_close_remove_worker(run: &TestRun) {
    let mut active_device_id = None;
    while !run.is_stop() {
        let Some(device_id) = create_with_retry(run, None, None) else {
            break;
        };
        active_device_id = Some(device_id);
        if remove_with_retry(run, device_id, StagingDisposition::Adopt, true).is_some() {
            active_device_id = None;
        }
    }
    if let Some(device_id) = active_device_id {
        remove_once_best_effort(run, device_id, StagingDisposition::Adopt);
    }
}

pub(super) fn run_hold(run: &TestRun) {
    let prefix = run.config.name_prefix.clone();
    let disks = run.config.disks;
    for index in 0..disks {
        if run.is_stop() {
            break;
        }
        let friendly_name = format!("{prefix}-{index}");
        let Some(device_id) = create_with_retry(run, None, Some(&friendly_name)) else {
            break;
        };
        if let Some(slot) = run.hold_entries.get(index) {
            let _ = slot.set(super::model::HoldEntry {
                index,
                device_id,
                friendly_name,
                removed: std::sync::atomic::AtomicBool::new(false),
            });
        }
        run.note_progress();
    }
    if !run.is_stop() {
        while !run.is_stop() {
            thread::sleep(WATCHDOG_INTERVAL);
            run.note_progress();
        }
    }
    if run.has_fatal() {
        /* Keep the scene for the fatal dump; the shell shutdown still closes
        the backend after diagnostics finish. */
        return;
    }
    for entry in run.hold_entries.iter().filter_map(std::sync::OnceLock::get) {
        if entry.removed.load(std::sync::atomic::Ordering::Acquire) {
            continue;
        }
        let _ = remove_with_retry(run, entry.device_id, StagingDisposition::Adopt, false);
        entry
            .removed
            .store(true, std::sync::atomic::Ordering::Release);
    }
}
