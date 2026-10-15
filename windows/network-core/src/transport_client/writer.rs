//! Outbound writer queues: priority, coalescing and queue diagnostics.

use std::collections::VecDeque;

use mio::Waker;

use crate::diagnostics::elapsed_micros;
use crate::diagnostics::monotonic_micros;

use super::*;

impl WriterQueues {
    pub(super) fn new(wake: Arc<Waker>) -> Self {
        Self {
            state: Mutex::new(WriterQueueState::default()),
            ready: Condvar::new(),
            wake: QueueWake::Driver(wake),
        }
    }

    #[cfg(test)]
    pub(super) fn new_for_test() -> Self {
        Self {
            state: Mutex::new(WriterQueueState::default()),
            ready: Condvar::new(),
            wake: QueueWake::Test,
        }
    }

    pub(super) fn enqueue(
        &self,
        priority: QueuePriority,
        payload: Vec<u8>,
    ) -> Result<(), TransportError> {
        self.enqueue_until(priority, payload, None, None)
    }

    pub(super) fn enqueue_with_timeout(
        &self,
        priority: QueuePriority,
        payload: Vec<u8>,
        timeout: Duration,
    ) -> Result<(), TransportError> {
        self.enqueue_until(priority, payload, Some(Instant::now() + timeout), None)
    }

    pub(super) fn enqueue_until(
        &self,
        priority: QueuePriority,
        payload: Vec<u8>,
        deadline: Option<Instant>,
        completion: Option<Sender<()>>,
    ) -> Result<(), TransportError> {
        let mut state = self.state.lock().expect("writer queue poisoned");
        loop {
            if state.closed {
                return Err(TransportError::ConnectionClosed);
            }

            let queue_len = match priority {
                QueuePriority::Heartbeat => state.heartbeat.len(),
                QueuePriority::Urgent => state.urgent.len(),
                QueuePriority::Normal => state.normal.len(),
            };
            let capacity = match priority {
                QueuePriority::Heartbeat => HEARTBEAT_QUEUE_CAPACITY,
                QueuePriority::Urgent => URGENT_QUEUE_CAPACITY,
                QueuePriority::Normal => OUTBOUND_QUEUE_CAPACITY,
            };
            if queue_len < capacity {
                let frame = QueuedFrame {
                    payload,
                    enqueued_micros: monotonic_micros(),
                    completion,
                };
                match priority {
                    QueuePriority::Heartbeat => state.heartbeat.push_back(frame),
                    QueuePriority::Urgent => state.urgent.push_back(frame),
                    QueuePriority::Normal => state.normal.push_back(frame),
                }
                self.ready.notify_all();
                drop(state);
                self.wake_driver();
                return Ok(());
            }

            state = match deadline {
                None => self.ready.wait(state).expect("writer queue poisoned"),
                Some(deadline) => {
                    let remaining = deadline.saturating_duration_since(Instant::now());
                    if remaining.is_zero() {
                        return Err(TransportError::QueueTimeout);
                    }
                    let (state, wait_result) = self
                        .ready
                        .wait_timeout(state, remaining)
                        .expect("writer queue poisoned");
                    if wait_result.timed_out() {
                        return Err(TransportError::QueueTimeout);
                    }
                    state
                }
            };
        }
    }

    #[cfg(test)]
    pub(super) fn recv_next(&self) -> Option<Vec<u8>> {
        let mut state = self.state.lock().expect("writer queue poisoned");
        loop {
            if let Some(payload) = state.heartbeat.pop_front() {
                self.ready.notify_all();
                return Some(payload.payload);
            }
            if let Some(payload) = state.urgent.pop_front() {
                self.ready.notify_all();
                return Some(payload.payload);
            }
            if let Some(payload) = state.normal.pop_front() {
                self.ready.notify_all();
                return Some(payload.payload);
            }
            if state.closed {
                return None;
            }
            state = self.ready.wait(state).expect("writer queue poisoned");
        }
    }

    pub(super) fn try_recv_next(&self) -> Option<DequeuedFrame> {
        let mut state = self.state.lock().expect("writer queue poisoned");
        let frame = state
            .heartbeat
            .pop_front()
            .map(|frame| (frame, QueuePriority::Heartbeat))
            .or_else(|| {
                state
                    .urgent
                    .pop_front()
                    .map(|frame| (frame, QueuePriority::Urgent))
            })
            .or_else(|| {
                state
                    .normal
                    .pop_front()
                    .map(|frame| (frame, QueuePriority::Normal))
            });
        if frame.is_some() {
            self.ready.notify_all();
        }
        frame.map(|(frame, priority)| DequeuedFrame {
            payload: frame.payload,
            enqueued_micros: frame.enqueued_micros,
            priority,
            completion: frame.completion,
        })
    }

    pub(super) fn is_closed(&self) -> bool {
        self.state.lock().expect("writer queue poisoned").closed
    }

    pub(super) fn close(&self) {
        let mut state = self.state.lock().expect("writer queue poisoned");
        if state.closed {
            return;
        }
        state.closed = true;
        state.heartbeat.clear();
        state.urgent.clear();
        state.normal.clear();
        self.ready.notify_all();
        drop(state);
        self.wake_driver();
    }

    pub(super) fn wake_driver(&self) {
        match &self.wake {
            QueueWake::Driver(wake) => {
                let _ = wake.wake();
            }
            #[cfg(test)]
            QueueWake::Test => {}
        }
    }

    pub(super) fn try_diagnostic_snapshot(&self, snapshot: &mut TransportDiagnosticSnapshot) {
        let state = match self.state.try_lock() {
            Ok(state) => state,
            Err(TryLockError::WouldBlock) => return,
            Err(TryLockError::Poisoned(error)) => error.into_inner(),
        };
        snapshot.queue_available = true;
        snapshot.queue_closed = state.closed;
        snapshot.heartbeat_queue_depth = saturating_u32(state.heartbeat.len());
        snapshot.urgent_queue_depth = saturating_u32(state.urgent.len());
        snapshot.normal_queue_depth = saturating_u32(state.normal.len());
        snapshot.oldest_heartbeat_age_micros =
            queue_age(&state.heartbeat, snapshot.captured_micros);
        snapshot.oldest_urgent_age_micros = queue_age(&state.urgent, snapshot.captured_micros);
        snapshot.oldest_normal_age_micros = queue_age(&state.normal, snapshot.captured_micros);
    }
}

impl QueuePriority {
    pub(super) fn diagnostic_value(self) -> u8 {
        match self {
            Self::Heartbeat => 1,
            Self::Urgent => 2,
            Self::Normal => 3,
        }
    }
}

pub(super) fn queue_age(queue: &VecDeque<QueuedFrame>, now: u64) -> u64 {
    queue
        .front()
        .map(|frame| elapsed_micros(now, frame.enqueued_micros))
        .unwrap_or(0)
}
