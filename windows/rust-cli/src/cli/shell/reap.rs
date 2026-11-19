use std::sync::Arc;
use std::sync::Mutex;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::Ordering;
use std::thread;
use std::time::Duration;

use crate::cli::host::AppResult;
use crate::cli::host::CliHost;

pub(super) fn reap_host_responses(host: &Arc<Mutex<CliHost>>) {
    loop {
        let result = host
            .lock()
            .expect("host poisoned")
            .poll_managed_disk_response();
        match result {
            Ok(Some(_response)) => {}
            Ok(None) => break,
            Err(error) => {
                eprintln!("error: host-response-poll-failed: {}", error);
                break;
            }
        }
    }
}

/* 事件处理器只处理一条事件；处理器内部标记的失败不结束循环。只有轮询本身
返回错误时才停止，返回已处理条数。 */
pub(super) fn drain_disk_events<E, P, H>(mut poll: P, mut handle: H) -> AppResult<usize>
where
    P: FnMut() -> AppResult<Option<E>>,
    H: FnMut(&E),
{
    let mut processed = 0;
    loop {
        match poll()? {
            Some(event) => {
                handle(&event);
                processed += 1;
            }
            None => return Ok(processed),
        }
    }
}

pub(super) fn reap_host_disk_events(host: &Arc<Mutex<CliHost>>) {
    let result = {
        let mut host = host.lock().expect("host poisoned");
        drain_disk_events(
            || host.poll_managed_disk_event(),
            |event| {
                eprintln!(
                    "notice: disk-event target={}, type={:?}",
                    event.event.target_id, event.event.event_type
                );
            },
        )
    };
    if let Err(error) = result {
        eprintln!("error: host-disk-event-poll-failed: {}", error);
    }
}

pub(super) fn reap_host_session_notices(host: &Arc<Mutex<CliHost>>) {
    loop {
        let result = host
            .lock()
            .expect("host poisoned")
            .poll_managed_session_notice();
        match result {
            Ok(Some(_notice)) => {}
            Ok(None) => break,
            Err(error) => {
                eprintln!("error: host-session-notice-poll-failed: {}", error);
                break;
            }
        }
    }
}

pub(super) fn reap_dead_network_disks(host: &Arc<Mutex<CliHost>>) {
    match host
        .lock()
        .expect("host poisoned")
        .reap_dead_network_disks()
    {
        Ok(removed) => {
            for target_id in removed {
                eprintln!("notice: removed dead network target={}", target_id);
            }
        }
        Err(error) => eprintln!("error: auto-remove-dead-network-disks: {}", error),
    }
}

pub(super) fn reap_network_data_changed(host: &Arc<Mutex<CliHost>>) {
    if let Err(error) = host
        .lock()
        .expect("host poisoned")
        .apply_network_data_changed()
    {
        eprintln!("error: apply-network-data-changed: {}", error);
    }
}

pub(super) struct DeadNetworkReaper {
    stop: Arc<AtomicBool>,
    thread: thread::JoinHandle<()>,
}

pub(super) fn start_dead_network_reaper(host: Arc<Mutex<CliHost>>) -> DeadNetworkReaper {
    let stop = Arc::new(AtomicBool::new(false));
    let stop_flag = Arc::clone(&stop);
    let thread = thread::spawn(move || {
        while !stop_flag.load(Ordering::Acquire) {
            reap_host_disk_events(&host);
            reap_host_responses(&host);
            reap_host_session_notices(&host);
            reap_network_data_changed(&host);
            reap_dead_network_disks(&host);
            thread::sleep(Duration::from_millis(200));
        }
    });
    DeadNetworkReaper { stop, thread }
}

pub(super) fn stop_dead_network_reaper(reaper: DeadNetworkReaper) {
    reaper.stop.store(true, Ordering::Release);
    let _ = reaper.thread.join();
}
