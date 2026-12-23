mod control;
mod dispatch;
mod lifecycle;
mod open;
#[cfg(feature = "probe")]
pub use open::AuthGrant;
mod request;
mod snapshot;
mod socket;
mod types;

pub(super) use control::{Control, ControlError};
pub(super) use types::*;

use dispatch::dispatch_loop;
use socket::io_loop;
use std::collections::HashMap;
use std::collections::HashSet;
use std::collections::VecDeque;
use std::sync::Arc;
use std::sync::Condvar;
use std::sync::Mutex;
use std::sync::Weak;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::AtomicU32;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::Ordering;
use std::sync::mpsc;
use std::sync::mpsc::SyncSender;
use std::thread::JoinHandle;
use std::time::Duration;
use std::time::Instant;

use mio::Poll;
use mio::Token;
use mio::Waker;
use mio::net::TcpStream as MioTcpStream;

use crate::diagnostics::NetworkDisconnectReason;
use crate::endpoint::Endpoint;
use crate::error::NetworkClientError;
use crate::error::control_timeout_error;
use crate::protocol;
use crate::transport::BootstrappedTransport;
use crate::transport::encode_frame;
use crate::types::SessionCloseReason;

pub(crate) struct Connection {
    pub(crate) generation: u64,
    endpoint: Weak<Endpoint>,
    started_at: Instant,
    closed: AtomicBool,
    queues: Mutex<SendQueues>,
    queue_cv: Condvar,
    queue_wake_pending: AtomicBool,
    waker: Arc<Waker>,
    state: Mutex<ConnectionState>,
    metrics: Mutex<TransportMetrics>,
    next_request_id: AtomicU64,
    next_owner_id: AtomicU64,
    auth_in_flight: AtomicBool,
    open_in_flight: AtomicBool,
    notice_handler_in_flight: AtomicBool,
    response_handler_in_flight: AtomicBool,
    inbound_pending: Arc<AtomicU32>,
    open_lane: OpenLane,
    config: ConnectionConfig,
    bytes_read: AtomicU64,
    bytes_written: AtomicU64,
    threads: Mutex<Vec<JoinHandle<()>>>,
}

impl Connection {
    pub(crate) fn start(
        endpoint: Weak<Endpoint>,
        generation: u64,
        transport: BootstrappedTransport,
        config: ConnectionConfig,
    ) -> Result<Arc<Self>, NetworkClientError> {
        let std_tcp = transport.tcp;
        std_tcp
            .set_nonblocking(true)
            .map_err(|error| NetworkClientError::Transport(format!("set nonblocking: {error}")))?;
        let mio_tcp = MioTcpStream::from_std(std_tcp);
        let poll = Poll::new()
            .map_err(|error| NetworkClientError::Transport(format!("create poll: {error}")))?;
        let waker =
            Arc::new(Waker::new(poll.registry(), TOKEN_WAKER).map_err(|error| {
                NetworkClientError::Transport(format!("create waker: {error}"))
            })?);
        let queue_limits = config.queue_limits;
        let connection = Arc::new(Self {
            generation,
            endpoint,
            started_at: Instant::now(),
            closed: AtomicBool::new(false),
            queues: Mutex::new(SendQueues::new(queue_limits)),
            queue_cv: Condvar::new(),
            queue_wake_pending: AtomicBool::new(false),
            waker,
            state: Mutex::new(ConnectionState::new()),
            metrics: Mutex::new(TransportMetrics::new(true)),
            next_request_id: AtomicU64::new(1),
            next_owner_id: AtomicU64::new(1),
            auth_in_flight: AtomicBool::new(false),
            open_in_flight: AtomicBool::new(false),
            notice_handler_in_flight: AtomicBool::new(false),
            response_handler_in_flight: AtomicBool::new(false),
            inbound_pending: Arc::new(AtomicU32::new(0)),
            open_lane: OpenLane::new(),
            config,
            bytes_read: AtomicU64::new(0),
            bytes_written: AtomicU64::new(0),
            threads: Mutex::new(Vec::new()),
        });

        let (dispatch_tx, dispatch_rx) = mpsc::channel::<Vec<u8>>();
        let dispatch_connection = Arc::clone(&connection);
        let dispatch_handle =
            crate::threads::spawn(format!("nc-dispatch-{generation}"), move || {
                dispatch_loop(dispatch_connection, dispatch_rx)
            })
            .map_err(|error| NetworkClientError::Transport(format!("spawn dispatch: {error}")))?;

        let io_connection = Arc::clone(&connection);
        let io_handle = crate::threads::spawn(format!("nc-io-{generation}"), move || {
            io_loop(io_connection, poll, mio_tcp, transport.tls, dispatch_tx)
        })
        .map_err(|error| NetworkClientError::Transport(format!("spawn io: {error}")))?;

        connection
            .threads
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .extend([io_handle, dispatch_handle]);
        Ok(connection)
    }

    pub(crate) fn is_alive(&self) -> bool {
        !self.closed.load(Ordering::Acquire)
    }

    pub(crate) fn bandwidth_estimate_bytes_per_second(&self) -> Option<f64> {
        let elapsed = self.started_at.elapsed().as_secs_f64();
        if elapsed <= 0.0 {
            return None;
        }
        let bytes = self
            .bytes_read
            .load(Ordering::Relaxed)
            .saturating_add(self.bytes_written.load(Ordering::Relaxed));
        if bytes == 0 {
            return None;
        }
        Some(bytes as f64 / elapsed)
    }

    pub(crate) fn bandwidth_estimate_gbps(&self) -> Option<f64> {
        self.bandwidth_estimate_bytes_per_second()
            .map(|bytes_per_second| bytes_per_second * 8.0 / 1_000_000_000.0)
    }

    fn wake(&self) {
        if self
            .queue_wake_pending
            .compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire)
            .is_ok()
        {
            let _ = self.waker.wake();
        }
    }

    pub(crate) fn acquire_open_lane<F>(
        &self,
        cancelled: F,
    ) -> Result<OpenLaneGuard<'_>, NetworkClientError>
    where
        F: Fn() -> bool,
    {
        let mut in_use = self
            .open_lane
            .in_use
            .lock()
            .unwrap_or_else(|e| e.into_inner());
        loop {
            if self.closed.load(Ordering::Acquire) {
                return Err(NetworkClientError::Transport(
                    "connection closed".to_owned(),
                ));
            }
            if cancelled() {
                return Err(NetworkClientError::SessionUnavailable);
            }
            if !*in_use {
                *in_use = true;
                return Ok(OpenLaneGuard {
                    lane: &self.open_lane,
                });
            }
            let (guard, _) = self
                .open_lane
                .condvar
                .wait_timeout(in_use, Duration::from_millis(10))
                .unwrap_or_else(|e| e.into_inner());
            in_use = guard;
        }
    }

    // Logical IDs can be reused while the previous attempt is still cleaning up.
    pub(crate) fn allocate_owner_id(&self) -> u64 {
        self.next_owner_id.fetch_add(1, Ordering::Relaxed)
    }

    pub(crate) fn unregister_wire_session(&self, wire_session_id: u64, owner_id: u64) -> bool {
        let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
        if state
            .wire_sessions
            .get(&wire_session_id)
            .is_some_and(|(owner, _)| *owner != owner_id)
        {
            return false;
        }
        state.wire_sessions.remove(&wire_session_id);
        true
    }

    pub(crate) fn evict_owner(&self, owner_id: u64, error: NetworkClientError) {
        let mut queues = self.queues.lock().unwrap_or_else(|e| e.into_inner());
        queues.evict_owner(owner_id);
        let failed: Vec<PendingRequest> = {
            let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
            let keys: Vec<u64> = state
                .pending
                .iter()
                .filter(|(_, pending)| pending.owner_id == owner_id)
                .map(|(id, _)| *id)
                .collect();
            keys.into_iter()
                .filter_map(|id| state.pending.remove(&id))
                .collect()
        };
        drop(queues);
        self.queue_cv.notify_all();
        for pending in failed {
            if let Some(completion) = pending.completion {
                let _ = completion.send(Err(error.clone()));
            }
        }
        self.wake();
    }
}

impl ExpectedSession {
    fn fixed_session_id(self) -> Option<u64> {
        match self {
            ExpectedSession::Fixed(id) => Some(id),
            ExpectedSession::OpenNew => None,
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn queued(priority: Priority, kind: QueueKind, owner_id: u64) -> QueuedFrame {
        QueuedFrame {
            frame: vec![1, 2, 3],
            priority,
            request_id: None,
            owner_id,
            kind,
            completion: None,
            enqueued_at: Instant::now(),
        }
    }

    #[test]
    fn normal_queue_preserves_data_before_later_pause() {
        let mut queues = SendQueues::new(QueueLimits::default());
        assert!(
            queues
                .try_enqueue(queued(Priority::Normal, QueueKind::Data, 1))
                .is_ok()
        );
        assert!(
            queues
                .try_enqueue(queued(Priority::Normal, QueueKind::Control, 1))
                .is_ok()
        );
        let first = queues.pop_next().unwrap();
        let second = queues.pop_next().unwrap();
        assert_eq!(first.kind, QueueKind::Data);
        assert_eq!(second.kind, QueueKind::Control);
    }

    #[test]
    fn owner_eviction_preserves_close_notices() {
        let mut queues = SendQueues::new(QueueLimits::default());
        assert!(
            queues
                .try_enqueue(queued(Priority::Urgent, QueueKind::CloseNotice, 2))
                .is_ok()
        );
        assert!(
            queues
                .try_enqueue(queued(Priority::Urgent, QueueKind::CloseNotice, 3))
                .is_ok()
        );
        assert!(queues.normal.is_empty());
        assert_eq!(queues.urgent.len(), 2);
        assert!(
            queues
                .urgent
                .iter()
                .all(|frame| frame.kind == QueueKind::CloseNotice)
        );
        queues.evict_owner(2);
        assert_eq!(queues.urgent.len(), 2);
        queues.evict_owner(3);
        assert_eq!(queues.urgent.len(), 2);
    }
}
