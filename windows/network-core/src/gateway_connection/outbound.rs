//! Session-owned outbound queues: priority, pause gate, rewrite and queue diagnostics.

use std::collections::HashSet;
use std::collections::VecDeque;
use std::sync::Arc;
use std::sync::Condvar;
use std::sync::Mutex;
use std::sync::TryLockError;
use std::sync::mpsc::Sender;
use std::time::Duration;
use std::time::Instant;

use mio::Waker;

use crate::diagnostics::TransportDiagnosticSnapshot;
use crate::diagnostics::elapsed_micros;
use crate::diagnostics::monotonic_micros;
use crate::transport_client::Outbound;
use crate::transport_client::OutboundFrame;
use crate::transport_client::TransportError;

use super::support::saturating_u32;

const OUTBOUND_QUEUE_CAPACITY: usize = 64;
const URGENT_QUEUE_CAPACITY: usize = 16;
const HEARTBEAT_QUEUE_CAPACITY: usize = 4;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum QueuePriority {
    Urgent,
    Normal,
    Heartbeat,
}

impl QueuePriority {
    fn diagnostic_value(self) -> u8 {
        match self {
            Self::Heartbeat => 1,
            Self::Urgent => 2,
            Self::Normal => 3,
        }
    }
}

pub(crate) struct OutboundQueues {
    state: Mutex<WriterQueueState>,
    ready: Condvar,
    waker: Mutex<Option<Arc<Waker>>>,
}

#[derive(Debug, Default)]
struct WriterQueueState {
    heartbeat: VecDeque<QueuedFrame>,
    urgent: VecDeque<QueuedFrame>,
    normal: VecDeque<QueuedFrame>,
    paused_sessions: HashSet<u64>,
    closed: bool,
}

#[derive(Debug)]
struct QueuedFrame {
    payload: Vec<u8>,
    enqueued_micros: u64,
    completion: Option<Sender<()>>,
    session_id: u64,
    raw_len: u32,
    version: u16,
}

fn payload_session_id(payload: &[u8]) -> u64 {
    if payload.len() < crate::protocol_client::HEADER_SIZE {
        return 0;
    }
    u64::from_be_bytes(payload[16..24].try_into().expect("session id bytes"))
}

fn unpaused_normal_index(state: &WriterQueueState) -> Option<usize> {
    state
        .normal
        .iter()
        .position(|frame| !state.paused_sessions.contains(&frame.session_id))
}

impl OutboundQueues {
    pub(crate) fn new() -> Self {
        Self {
            state: Mutex::new(WriterQueueState::default()),
            ready: Condvar::new(),
            waker: Mutex::new(None),
        }
    }

    #[cfg(test)]
    pub(crate) fn enqueue(
        &self,
        priority: QueuePriority,
        payload: Vec<u8>,
    ) -> Result<(), TransportError> {
        self.enqueue_until(priority, payload, None, None)
    }

    pub(crate) fn enqueue_data(
        &self,
        payload: Vec<u8>,
        raw_len: u32,
        version: u16,
    ) -> Result<(), TransportError> {
        let session_id = payload_session_id(&payload);
        self.enqueue_until_with_meta(
            QueuePriority::Normal,
            payload,
            session_id,
            raw_len,
            version,
            None,
            None,
        )
    }

    pub(crate) fn set_session_paused(&self, session_id: u64, paused: bool) {
        let mut state = self.state.lock().expect("writer queue poisoned");
        if paused {
            state.paused_sessions.insert(session_id);
        } else {
            state.paused_sessions.remove(&session_id);
        }
        self.ready.notify_all();
    }

    pub(crate) fn rewrite_session_normal_frames(&self, session_id: u64) -> usize {
        let mut state = self.state.lock().expect("writer queue poisoned");
        let mut rewritten = 0;
        for frame in state.normal.iter_mut() {
            if frame.session_id != session_id || frame.raw_len == 0 {
                continue;
            }
            if let Some(payload) = crate::protocol_client::rewrite_write_request_to_raw(
                &frame.payload,
                frame.raw_len,
                frame.version,
            ) {
                frame.payload = payload;
                frame.version = 0;
                rewritten += 1;
            }
        }
        if rewritten > 0 {
            self.ready.notify_all();
        }
        rewritten
    }

    pub(crate) fn enqueue_with_timeout(
        &self,
        priority: QueuePriority,
        payload: Vec<u8>,
        timeout: Duration,
    ) -> Result<(), TransportError> {
        self.enqueue_until(priority, payload, Some(Instant::now() + timeout), None)
    }

    pub(crate) fn enqueue_until(
        &self,
        priority: QueuePriority,
        payload: Vec<u8>,
        deadline: Option<Instant>,
        completion: Option<Sender<()>>,
    ) -> Result<(), TransportError> {
        self.enqueue_until_with_meta(priority, payload, 0, 0, 0, deadline, completion)
    }

    #[allow(clippy::too_many_arguments)]
    pub(crate) fn enqueue_until_with_meta(
        &self,
        priority: QueuePriority,
        payload: Vec<u8>,
        session_id: u64,
        raw_len: u32,
        version: u16,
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
                    session_id,
                    raw_len,
                    version,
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

    fn try_next(&self) -> Option<OutboundFrame> {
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
                unpaused_normal_index(&state).map(|index| {
                    (
                        state.normal.remove(index).expect("normal frame index"),
                        QueuePriority::Normal,
                    )
                })
            });
        if frame.is_some() {
            self.ready.notify_all();
        }
        frame.map(|(frame, priority)| OutboundFrame {
            payload: frame.payload,
            enqueued_micros: frame.enqueued_micros,
            priority: priority.diagnostic_value(),
            completion: frame.completion,
        })
    }

    fn is_closed(&self) -> bool {
        self.state.lock().expect("writer queue poisoned").closed
    }

    fn close(&self) {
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

    fn wake_driver(&self) {
        if let Some(wake) = self.waker.lock().expect("writer waker poisoned").as_ref() {
            let _ = wake.wake();
        }
    }

    pub(crate) fn fill_diagnostics(&self, snapshot: &mut TransportDiagnosticSnapshot) {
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

impl Outbound for OutboundQueues {
    fn try_next(&self) -> Option<OutboundFrame> {
        OutboundQueues::try_next(self)
    }

    fn is_closed(&self) -> bool {
        OutboundQueues::is_closed(self)
    }

    fn close(&self) {
        OutboundQueues::close(self)
    }

    fn attach_waker(&self, waker: Arc<Waker>) {
        *self.waker.lock().expect("writer waker poisoned") = Some(waker);
    }

    fn fill_diagnostics(&self, snapshot: &mut TransportDiagnosticSnapshot) {
        OutboundQueues::fill_diagnostics(self, snapshot)
    }
}

fn queue_age(queue: &VecDeque<QueuedFrame>, now: u64) -> u64 {
    queue
        .front()
        .map(|frame| elapsed_micros(now, frame.enqueued_micros))
        .unwrap_or(0)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn queue() -> OutboundQueues {
        OutboundQueues::new()
    }

    #[test]
    fn normal_frames_keep_fifo_order() {
        let outbound = queue();
        outbound
            .enqueue(QueuePriority::Normal, b"one".to_vec())
            .expect("enqueue one");
        outbound
            .enqueue(QueuePriority::Normal, b"two".to_vec())
            .expect("enqueue two");
        assert_eq!(outbound.try_next().expect("one").payload, b"one");
        assert_eq!(outbound.try_next().expect("two").payload, b"two");
    }

    #[test]
    fn urgent_frames_precede_normal_frames() {
        let outbound = queue();
        outbound
            .enqueue(QueuePriority::Normal, b"normal".to_vec())
            .expect("enqueue normal");
        outbound
            .enqueue(QueuePriority::Urgent, b"urgent".to_vec())
            .expect("enqueue urgent");
        assert_eq!(outbound.try_next().expect("urgent").payload, b"urgent");
        assert_eq!(outbound.try_next().expect("normal").payload, b"normal");
    }

    #[test]
    fn paused_session_holds_only_its_normal_frames() {
        let outbound = queue();
        outbound.set_session_paused(7, true);
        outbound
            .enqueue_until_with_meta(QueuePriority::Normal, b"held".to_vec(), 7, 0, 0, None, None)
            .expect("enqueue held");
        outbound
            .enqueue_until_with_meta(QueuePriority::Normal, b"live".to_vec(), 8, 0, 0, None, None)
            .expect("enqueue live");
        assert_eq!(outbound.try_next().expect("live").payload, b"live");
        assert!(outbound.try_next().is_none());
        outbound.set_session_paused(7, false);
        assert_eq!(outbound.try_next().expect("held").payload, b"held");
    }

    #[test]
    fn urgent_queue_bounds_waiters() {
        let outbound = queue();
        for index in 0..URGENT_QUEUE_CAPACITY {
            outbound
                .enqueue(QueuePriority::Urgent, vec![index as u8])
                .expect("enqueue urgent");
        }
        let deadline = Instant::now() + Duration::from_millis(10);
        let error = outbound
            .enqueue_until(
                QueuePriority::Urgent,
                b"overflow".to_vec(),
                Some(deadline),
                None,
            )
            .expect_err("urgent queue should be full");
        assert!(matches!(error, TransportError::QueueTimeout));
    }

    #[test]
    fn diagnostics_report_each_lane() {
        let outbound = queue();
        outbound
            .enqueue(QueuePriority::Heartbeat, b"heartbeat".to_vec())
            .expect("enqueue heartbeat");
        outbound
            .enqueue(QueuePriority::Urgent, b"urgent".to_vec())
            .expect("enqueue urgent");
        outbound
            .enqueue(QueuePriority::Normal, b"normal".to_vec())
            .expect("enqueue normal");
        let mut snapshot = TransportDiagnosticSnapshot::default();
        outbound.fill_diagnostics(&mut snapshot);
        assert_eq!(snapshot.heartbeat_queue_depth, 1);
        assert_eq!(snapshot.urgent_queue_depth, 1);
        assert_eq!(snapshot.normal_queue_depth, 1);
    }
}

#[cfg(test)]
mod rewrite_tests {
    use super::*;
    use crate::protocol_client::HEADER_SIZE;
    use compact::VERSION_V1;

    #[test]
    fn renegotiation_rewrites_queued_write_frames_to_raw() {
        let raw: Vec<u8> = (0..4096).map(|index| (index % 251) as u8).collect();
        let mut context = compact::CompactContext::for_version(VERSION_V1).expect("context");
        let encoded = context.encode(&raw).expect("encode");
        let code = encoded.code;
        let body = encoded.body;
        assert_ne!(code, 0);
        let mut payload = vec![0u8; HEADER_SIZE + 13 + body.len()];
        payload[16..24].copy_from_slice(&7u64.to_be_bytes());
        payload[HEADER_SIZE + 8..HEADER_SIZE + 12]
            .copy_from_slice(&(raw.len() as u32).to_be_bytes());
        payload[HEADER_SIZE + 12] = code;
        payload[HEADER_SIZE + 13..].copy_from_slice(&body);

        assert!(
            crate::protocol_client::rewrite_write_request_to_raw(
                &payload,
                raw.len() as u32,
                VERSION_V1
            )
            .is_some(),
            "direct rewrite should succeed"
        );
        let outbound = OutboundQueues::new();
        outbound
            .enqueue_until_with_meta(
                QueuePriority::Normal,
                payload,
                7,
                raw.len() as u32,
                VERSION_V1,
                None,
                None,
            )
            .expect("enqueue");
        assert_eq!(outbound.rewrite_session_normal_frames(7), 1);
        let rewritten = outbound.try_next().expect("frame").payload;
        assert_eq!(rewritten[HEADER_SIZE + 12], 0);
        assert_eq!(&rewritten[HEADER_SIZE + 13..], raw.as_slice());
    }
}
