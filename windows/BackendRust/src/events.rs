//! Event queue and the single AK notification consumer.
use crate::appkernel::{
    AK_STATUS_INSUFFICIENT_RESOURCES, AK_STATUS_NOT_FOUND, AkSessionNoticeType, AkStatus,
};
use crate::session::SessionInner;
use crate::types::Event;
use std::sync::{Weak, atomic::Ordering};
use std::time::{Duration, Instant};

impl SessionInner {
    pub(crate) fn enqueue_event(&self, mut event: Event) {
        let mut queue = self.events.lock().unwrap_or_else(|e| e.into_inner());
        if self.is_broken() || !self.is_open() {
            return;
        }
        if queue.events.len() >= queue.capacity {
            queue.events.clear();
            if !matches!(event, Event::SessionBroken { .. }) {
                event = Event::SessionBroken {
                    status: AK_STATUS_INSUFFICIENT_RESOURCES,
                };
            }
        }
        let broken = matches!(event, Event::SessionBroken { .. });
        queue.events.push_back(event);
        if broken {
            self.broken.store(true, Ordering::SeqCst);
            self.events_cv.notify_all();
            drop(queue);
            self.wake_all_disks();
        } else {
            self.events_cv.notify_one();
        }
    }

    pub(crate) fn next_event(&self, timeout: Option<Duration>) -> Option<Event> {
        let start = Instant::now();
        let mut queue = self.events.lock().unwrap_or_else(|e| e.into_inner());
        loop {
            if let Some(event) = queue.events.pop_front() {
                return Some(event);
            }
            if !self.accepts_new_io() {
                return None;
            }
            match timeout {
                None => {
                    queue = self
                        .events_cv
                        .wait(queue)
                        .unwrap_or_else(|e| e.into_inner());
                }
                Some(limit) => {
                    let elapsed = start.elapsed();
                    if elapsed >= limit {
                        return None;
                    }
                    let remaining = limit.saturating_sub(elapsed);
                    let (guard, _) = self
                        .events_cv
                        .wait_timeout(queue, remaining)
                        .unwrap_or_else(|e| e.into_inner());
                    queue = guard;
                }
            }
        }
    }

    fn collect_notifications(&self) -> Result<(), AkStatus> {
        let mut count = 0u64;
        while self.accepts_new_io() && self.backend.poll_response(self.session_handle)?.is_some() {
            count += 1;
        }
        if count != 0 {
            let mut diag = self.diagnostics.lock().unwrap_or_else(|e| e.into_inner());
            diag.responses_observed = diag.responses_observed.saturating_add(count);
        }
        let mut changed = count != 0;
        while self.accepts_new_io() {
            let Some(notice) = self.backend.poll_session_notice(self.session_handle)? else {
                break;
            };
            changed = true;
            if notice.Type == AkSessionNoticeType::Broken {
                self.enqueue_event(Event::SessionBroken {
                    status: notice.Status,
                });
            }
        }
        if changed {
            self.refresh_diag();
        }
        Ok(())
    }
}

pub(crate) fn run_notification_thread(weak: Weak<SessionInner>) {
    while let Some(session) = weak.upgrade() {
        if !session.accepts_new_io() {
            return;
        }
        if let Err(status) = session.collect_notifications() {
            if status != AK_STATUS_NOT_FOUND {
                session.enqueue_event(Event::SessionBroken { status });
            }
            return;
        }
        if !session.accepts_new_io() {
            return;
        }
        drop(session);
        std::thread::park_timeout(Duration::from_millis(50));
    }
}
