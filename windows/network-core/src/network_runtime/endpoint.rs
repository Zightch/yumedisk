//! Per-endpoint connection generation slots, connect-attempt tracking and the
//! acquire lease that keeps an endpoint alive while a caller holds it.

use std::sync::Arc;
use std::sync::Condvar;
use std::sync::Mutex;
use std::sync::atomic::AtomicUsize;
use std::sync::atomic::Ordering;

use crate::gateway_connection::GatewayConnection;
use crate::matrix_runtime::ConnectionAttemptId;
use crate::matrix_runtime::ConnectionGeneration;
use crate::matrix_runtime::EndpointKey;
use crate::matrix_runtime::EndpointPhase;
use crate::matrix_runtime::MatrixEvent;
use crate::reconnectable_session::GatewayRuntime;

use super::NetworkRuntime;

pub(super) struct EndpointEntry {
    pub(super) state: Mutex<EndpointState>,
    pub(super) changed: Condvar,
    pub(super) next_generation: Mutex<u64>,
    pub(super) attempts: Mutex<EndpointAttemptTracker>,
    pub(super) active_acquires: AtomicUsize,
}

#[derive(Default)]
pub(super) struct EndpointAttemptTracker {
    pub(super) next_sequence: u64,
    pub(super) active: Option<u64>,
    pub(super) active_generation: Option<u64>,
    pub(super) last_failed: Option<u64>,
}

impl EndpointAttemptTracker {
    pub(super) fn begin(&mut self, generation: u64) -> u64 {
        self.next_sequence = self.next_sequence.saturating_add(1);
        let sequence = self.next_sequence;
        self.active = Some(sequence);
        self.active_generation = Some(generation);
        sequence
    }

    pub(super) fn complete(&mut self, generation: u64, succeeded: bool) {
        if self.active_generation != Some(generation) {
            return;
        }
        let Some(sequence) = self.active.take() else {
            return;
        };
        self.active_generation = None;
        if !succeeded {
            self.last_failed = Some(sequence);
        }
    }

    pub(super) fn observed_attempt_failed(&self, observed: u64) -> bool {
        self.last_failed.is_some_and(|failed| failed >= observed)
    }
}

pub(super) enum EndpointState {
    Empty,
    Connecting(EndpointBinding),
    Ready(EndpointBinding),
}

#[derive(Clone)]
pub(super) struct EndpointBinding {
    pub(super) runtime: GatewayRuntime,
}

pub struct AcquiredEndpoint {
    pub connection: Arc<GatewayConnection>,
    pub runtime: GatewayRuntime,
    pub generation: ConnectionGeneration,
    pub(super) _lease: EndpointAcquireLease,
}

pub(super) struct EndpointAcquireLease {
    entry: Arc<EndpointEntry>,
}

impl EndpointAcquireLease {
    pub(super) fn new(entry: Arc<EndpointEntry>) -> Self {
        entry.active_acquires.fetch_add(1, Ordering::AcqRel);
        Self { entry }
    }
}

impl Drop for EndpointAcquireLease {
    fn drop(&mut self) {
        self.entry.active_acquires.fetch_sub(1, Ordering::AcqRel);
        self.entry.changed.notify_all();
    }
}

impl NetworkRuntime {
    pub fn runtime(&self, server_url: &str) -> Option<GatewayRuntime> {
        let key = EndpointKey::from_canonical(server_url.to_owned());
        let endpoints = self
            .inner
            .endpoints
            .lock()
            .expect("network runtime endpoints poisoned");
        let entry = endpoints.get(&key)?;
        let state = entry.state.lock().expect("network endpoint state poisoned");
        match &*state {
            EndpointState::Empty => None,
            EndpointState::Connecting(binding) | EndpointState::Ready(binding) => {
                Some(binding.runtime.clone())
            }
        }
    }

    pub fn runtime_for_connection(
        &self,
        server_url: &str,
        connection: &Arc<GatewayConnection>,
    ) -> Option<GatewayRuntime> {
        self.runtime(server_url).filter(|runtime| {
            runtime
                .connection()
                .is_some_and(|current| Arc::ptr_eq(&current, connection))
        })
    }

    pub fn connection_counts(&self) -> (usize, usize) {
        let endpoints = self
            .inner
            .endpoints
            .lock()
            .expect("network runtime endpoints poisoned");
        let connected = endpoints
            .values()
            .filter(|entry| {
                let state = entry.state.lock().expect("network endpoint state poisoned");
                match &*state {
                    EndpointState::Empty => false,
                    EndpointState::Connecting(binding) | EndpointState::Ready(binding) => {
                        binding.runtime.connection().is_some()
                    }
                }
            })
            .count();
        (endpoints.len(), connected)
    }

    pub fn release_endpoint_if_idle(&self, endpoint: &EndpointKey) -> bool {
        let removed = {
            let sessions = self
                .inner
                .sessions
                .lock()
                .expect("network runtime sessions poisoned");
            let pending = self
                .inner
                .pending_sessions
                .lock()
                .expect("network runtime pending sessions poisoned");
            if sessions.values().any(|record| record.endpoint == *endpoint)
                || pending.values().any(|candidate| candidate == endpoint)
            {
                return false;
            }
            let mut endpoints = self
                .inner
                .endpoints
                .lock()
                .expect("network runtime endpoints poisoned");
            if endpoints
                .get(endpoint)
                .is_some_and(|entry| entry.active_acquires.load(Ordering::Acquire) != 0)
            {
                return false;
            }
            endpoints.remove(endpoint)
        };

        let Some(entry) = removed else {
            self.inner
                .matrix
                .lock()
                .expect("network runtime matrix poisoned")
                .remove_endpoint_if_idle(endpoint);
            return false;
        };

        let runtime = {
            let state = entry.state.lock().expect("network endpoint state poisoned");
            match &*state {
                EndpointState::Empty => None,
                EndpointState::Connecting(binding) | EndpointState::Ready(binding) => {
                    Some(binding.runtime.clone())
                }
            }
        };
        if let Some(runtime) = runtime {
            runtime.close();
        }
        entry.changed.notify_all();
        self.inner
            .matrix
            .lock()
            .expect("network runtime matrix poisoned")
            .remove_endpoint_if_idle(endpoint);
        true
    }

    pub fn endpoint_snapshot(
        &self,
        endpoint: &EndpointKey,
    ) -> Option<crate::matrix_runtime::EndpointState> {
        self.inner
            .matrix
            .lock()
            .expect("network runtime matrix poisoned")
            .endpoint(endpoint)
            .cloned()
    }

    pub fn mark_online(&self, endpoint: &EndpointKey, generation: ConnectionGeneration) {
        if self.is_closing() {
            return;
        }
        let mut matrix = self
            .inner
            .matrix
            .lock()
            .expect("network runtime matrix poisoned");
        matrix.ensure_endpoint(endpoint.clone());
        let _ = matrix.apply(MatrixEvent::ConnectionOnline {
            endpoint: endpoint.clone(),
            generation,
        });
    }

    pub(super) fn mark_connecting(
        &self,
        endpoint: &EndpointKey,
        generation: ConnectionGeneration,
        one_shot: bool,
    ) {
        if self.is_closing() {
            return;
        }
        let mut matrix = self
            .inner
            .matrix
            .lock()
            .expect("network runtime matrix poisoned");
        matrix.ensure_endpoint(endpoint.clone());
        let attempt = ConnectionAttemptId::new(generation.get());
        matrix.set_endpoint_phase(
            endpoint,
            if one_shot {
                EndpointPhase::OneShotReconnecting(attempt)
            } else {
                EndpointPhase::Connecting(attempt)
            },
        );
    }

    pub(super) fn mark_connect_failed(
        &self,
        endpoint: &EndpointKey,
        generation: ConnectionGeneration,
    ) {
        if self.is_closing() {
            return;
        }
        let mut matrix = self
            .inner
            .matrix
            .lock()
            .expect("network runtime matrix poisoned");
        let attempt = ConnectionAttemptId::new(generation.get());
        if matrix.endpoint(endpoint).is_some_and(|state| {
            matches!(
                state.phase,
                EndpointPhase::Connecting(current)
                    | EndpointPhase::OneShotReconnecting(current)
                    if current == attempt
            )
        }) {
            matrix.set_endpoint_phase(endpoint, EndpointPhase::Offline);
        }
    }

    pub(super) fn mark_offline(&self, endpoint: &EndpointKey, generation: ConnectionGeneration) {
        if self.is_closing() {
            return;
        }
        let _ = self
            .inner
            .matrix
            .lock()
            .expect("network runtime matrix poisoned")
            .apply(MatrixEvent::ConnectionOffline {
                endpoint: endpoint.clone(),
                generation,
            });
    }

    pub(super) fn mark_recovering(
        &self,
        endpoint: &EndpointKey,
        generation: ConnectionGeneration,
        attempt: u64,
    ) {
        if self.is_closing() {
            return;
        }
        let _ = self
            .inner
            .matrix
            .lock()
            .expect("network runtime matrix poisoned")
            .apply(MatrixEvent::ConnectionRecovering {
                endpoint: endpoint.clone(),
                generation,
                attempt: ConnectionAttemptId::new(attempt),
            });
    }
}

pub(super) fn allocate_generation(entry: &EndpointEntry) -> ConnectionGeneration {
    let mut next = entry
        .next_generation
        .lock()
        .expect("network endpoint generation poisoned");
    *next = next.saturating_add(1).max(1);
    ConnectionGeneration::new(*next)
}
