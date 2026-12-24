use std::sync::Arc;
use std::sync::Mutex;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::Ordering;
use std::thread;
use std::time::Duration;

use backend_rust::Event;

use crate::backend::AppResult;
use crate::backend::CliHost;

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

fn describe_event(event: &Event) -> String {
    match event {
        Event::SessionBroken { status } => {
            format!("session-broken status=0x{:08X}", *status as u32)
        }
        Event::StopRequest { disk, attempt } => {
            format!("stop-request devid={} attempt={attempt}", disk.device_id())
        }
        Event::StopResult {
            disk,
            attempt,
            status,
        } => format!(
            "stop-result devid={} attempt={attempt} status=0x{:08X}",
            disk.device_id(),
            *status as u32
        ),
        Event::DeviceRemoved { disk } => {
            format!("device-removed devid={}", disk.device_id())
        }
    }
}

pub(super) fn reap_host_disk_events(host: &Arc<Mutex<CliHost>>) {
    let result = {
        let mut host = host.lock().expect("host poisoned");
        drain_disk_events(
            || host.poll_event(),
            |event| eprintln!("notice: disk-event {}", describe_event(event)),
        )
    };
    if let Err(error) = result {
        eprintln!("error: host-disk-event-poll-failed: {}", error);
    }
}

pub(super) fn reap_dead_network_disks(host: &Arc<Mutex<CliHost>>) {
    match host
        .lock()
        .expect("host poisoned")
        .reap_dead_network_disks()
    {
        Ok(removed) => {
            for device_id in removed {
                eprintln!("notice: removed dead network devid={}", device_id);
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
