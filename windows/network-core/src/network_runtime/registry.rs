//! Logical-session registration, matrix snapshot mirroring, disconnect notice
//! handling and runtime-wide shutdown.

use std::sync::Arc;

use crate::matrix_runtime::ConnectionGeneration;
use crate::matrix_runtime::MatrixEvent;
use crate::matrix_runtime::MatrixRuntime;
use crate::matrix_runtime::ReconnectPolicy;
use crate::protocol_client::SESSION_CLOSE_REASON_GATEWAY_SHUTDOWN;
use crate::protocol_client::SESSION_CLOSE_REASON_ROUTE_LOST;
use crate::protocol_client::SessionCloseNotice;
use crate::protocol_client::SessionDataChangedNotice;
use crate::reconnectable_session::GatewayRuntime;

use super::*;

impl NetworkRuntime {
    pub fn unregister_session(&self, logical_id: LogicalSessionId) {
        let record = self
            .inner
            .sessions
            .lock()
            .expect("network runtime sessions poisoned")
            .remove(&logical_id);
        let endpoint = record.as_ref().map(|record| record.endpoint.clone());
        if let Some(record) = record {
            let _ = record.session.close();
        }
        self.remove_matrix_session(logical_id);
        if let Some(endpoint) = endpoint {
            let has_sessions = self
                .inner
                .sessions
                .lock()
                .expect("network runtime sessions poisoned")
                .values()
                .any(|record| record.endpoint == endpoint);
            if !has_sessions {
                self.release_endpoint_if_idle(&endpoint);
            }
        }
    }

    pub fn close_all(&self) {
        let sessions = {
            let mut closing = self
                .inner
                .closing
                .lock()
                .expect("network runtime closing poisoned");
            *closing = true;
            let sessions = std::mem::take(
                &mut *self
                    .inner
                    .sessions
                    .lock()
                    .expect("network runtime sessions poisoned"),
            );
            self.inner
                .pending_sessions
                .lock()
                .expect("network runtime pending sessions poisoned")
                .clear();
            sessions
        };
        for (logical_id, record) in sessions {
            let _ = record.session.close();
            self.remove_matrix_session(logical_id);
        }

        let endpoints = std::mem::take(
            &mut *self
                .inner
                .endpoints
                .lock()
                .expect("network runtime endpoints poisoned"),
        )
        .into_values()
        .collect::<Vec<_>>();
        for entry in endpoints {
            let state = entry.state.lock().expect("network endpoint state poisoned");
            let runtime = match &*state {
                EndpointState::Empty => continue,
                EndpointState::Connecting(binding) | EndpointState::Ready(binding) => {
                    binding.runtime.clone()
                }
            };
            runtime.close();
            entry.changed.notify_all();
        }
        *self
            .inner
            .matrix
            .lock()
            .expect("network runtime matrix poisoned") = MatrixRuntime::default();
        self.set_event_handler(None);
    }

    pub fn session_snapshot(
        &self,
        logical_id: LogicalSessionId,
    ) -> Option<crate::matrix_runtime::LogicalSessionState> {
        self.inner
            .matrix
            .lock()
            .expect("network runtime matrix poisoned")
            .session(logical_id)
            .cloned()
    }

    pub fn matrix_diagnostic_snapshot(&self) -> MatrixDiagnosticSnapshot {
        let matrix = self
            .inner
            .matrix
            .lock()
            .expect("network runtime matrix poisoned");
        MatrixDiagnosticSnapshot {
            endpoints: matrix.endpoint_states(),
            sessions: matrix.session_states(),
        }
    }

    pub(super) fn mark_binding_ready(
        &self,
        logical_id: LogicalSessionId,
        generation: ConnectionGeneration,
        session_id: u64,
    ) {
        if self.is_closing() {
            return;
        }
        let mut matrix = self
            .inner
            .matrix
            .lock()
            .expect("network runtime matrix poisoned");
        let Some(revision) = matrix.session(logical_id).map(|state| state.revision) else {
            return;
        };
        let _ = matrix.apply(MatrixEvent::SessionBindingReady {
            session: logical_id,
            revision,
            generation,
            wire_session_id: session_id,
        });
    }

    pub(super) fn mark_session_terminal(
        &self,
        logical_id: LogicalSessionId,
        error: NetworkClientError,
    ) {
        if self.is_closing() {
            return;
        }
        let mut matrix = self
            .inner
            .matrix
            .lock()
            .expect("network runtime matrix poisoned");
        let Some(revision) = matrix.session(logical_id).map(|state| state.revision) else {
            return;
        };
        let _ = matrix.apply(MatrixEvent::SessionTerminal {
            session: logical_id,
            revision,
        });
        drop(matrix);
        self.emit_event(NetworkRuntimeEvent::SessionTerminal {
            logical_session_id: logical_id,
            error,
        });
    }

    pub(super) fn mark_binding_lost(
        &self,
        logical_id: LogicalSessionId,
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
        let Some(revision) = matrix.session(logical_id).map(|state| state.revision) else {
            return;
        };
        let _ = matrix.apply(MatrixEvent::SessionBindingLost {
            session: logical_id,
            revision,
            generation,
        });
    }

    pub(super) fn handle_session_notice(
        &self,
        endpoint: &EndpointKey,
        generation: ConnectionGeneration,
        notice: SessionCloseNotice,
    ) {
        if self.is_closing() {
            return;
        }
        let logical_id = {
            self.inner
                .matrix
                .lock()
                .expect("network runtime matrix poisoned")
                .logical_session_for_binding(endpoint, generation, notice.session_id)
        };
        let Some(logical_id) = logical_id else {
            return;
        };

        let session = self
            .inner
            .sessions
            .lock()
            .expect("network runtime sessions poisoned")
            .get(&logical_id)
            .map(|record| record.session.clone());
        let Some(session) = session else {
            return;
        };
        match notice.reason_code {
            SESSION_CLOSE_REASON_ROUTE_LOST => {
                self.mark_binding_lost(logical_id, generation);
                if !session.request_session_restore(generation.get()) {
                    session.mark_terminal(NetworkClientError::SessionUnavailable);
                }
            }
            SESSION_CLOSE_REASON_GATEWAY_SHUTDOWN => session.request_reconnect(),
            _ => session.mark_terminal(NetworkClientError::SessionUnavailable),
        }
    }

    pub(super) fn handle_session_data_changed(
        &self,
        endpoint: &EndpointKey,
        generation: ConnectionGeneration,
        notice: SessionDataChangedNotice,
    ) {
        if self.is_closing() {
            return;
        }
        let logical_id = {
            self.inner
                .matrix
                .lock()
                .expect("network runtime matrix poisoned")
                .logical_session_for_binding(endpoint, generation, notice.session_id)
        };
        if let Some(logical_session_id) = logical_id {
            self.emit_event(NetworkRuntimeEvent::SessionDataChanged { logical_session_id });
        }
    }

    pub(super) fn bind_matrix_session(
        &self,
        logical_id: LogicalSessionId,
        generation: ConnectionGeneration,
        session_id: u64,
    ) -> Result<(), NetworkClientError> {
        let mut matrix = self
            .inner
            .matrix
            .lock()
            .expect("network runtime matrix poisoned");
        let revision = matrix
            .session(logical_id)
            .map(|state| state.revision)
            .ok_or(NetworkClientError::SessionUnavailable)?;
        matrix
            .apply(MatrixEvent::SessionBindingReady {
                session: logical_id,
                revision,
                generation,
                wire_session_id: session_id,
            })
            .map_err(|_| NetworkClientError::SessionUnavailable)
    }

    pub(super) fn register_matrix_session(
        &self,
        logical_id: LogicalSessionId,
        endpoint: &EndpointKey,
        reconnect: ReconnectPolicy,
    ) -> Result<(), NetworkClientError> {
        self.inner
            .matrix
            .lock()
            .expect("network runtime matrix poisoned")
            .register_session(logical_id, endpoint.clone(), reconnect)
            .map(|_| ())
            .map_err(|_| NetworkClientError::InvalidState("logical_session"))
    }

    pub(super) fn remove_matrix_session(&self, logical_id: LogicalSessionId) {
        let _ = self
            .inner
            .matrix
            .lock()
            .expect("network runtime matrix poisoned")
            .remove_session(logical_id);
    }

    pub(super) fn install_runtime_handlers(
        &self,
        endpoint: &EndpointKey,
        entry: &Arc<EndpointEntry>,
        runtime: &GatewayRuntime,
    ) {
        let weak_inner = Arc::downgrade(&self.inner);
        let endpoint_key = endpoint.clone();
        // handler 持有 entry 的弱引用，避免 entry → runtime → handler → entry 的环
        // 让 idle endpoint 无法释放。
        let weak_entry = Arc::downgrade(entry);
        runtime.set_connection_online_handler(Some(Arc::new(move |generation| {
            let Some(entry) = weak_entry.upgrade() else {
                return;
            };
            entry
                .attempts
                .lock()
                .expect("network endpoint attempts poisoned")
                .complete(generation, true);
            if let Some(inner) = weak_inner.upgrade() {
                NetworkRuntime { inner }
                    .mark_online(&endpoint_key, ConnectionGeneration::new(generation));
            }
            entry.changed.notify_all();
        })));

        let weak_inner = Arc::downgrade(&self.inner);
        let endpoint_key = endpoint.clone();
        let weak_entry = Arc::downgrade(entry);
        runtime.set_connection_offline_handler(Some(Arc::new(move |generation| {
            let Some(entry) = weak_entry.upgrade() else {
                return;
            };
            entry
                .attempts
                .lock()
                .expect("network endpoint attempts poisoned")
                .complete(generation, false);
            if let Some(inner) = weak_inner.upgrade() {
                NetworkRuntime { inner }
                    .mark_offline(&endpoint_key, ConnectionGeneration::new(generation));
            }
            entry.changed.notify_all();
        })));

        let weak_inner = Arc::downgrade(&self.inner);
        let endpoint_key = endpoint.clone();
        let weak_entry = Arc::downgrade(entry);
        runtime.set_connection_recovering_handler(Some(Arc::new(move |generation, attempt| {
            let Some(entry) = weak_entry.upgrade() else {
                return;
            };
            entry
                .attempts
                .lock()
                .expect("network endpoint attempts poisoned")
                .begin(generation);
            if let Some(inner) = weak_inner.upgrade() {
                NetworkRuntime { inner }.mark_recovering(
                    &endpoint_key,
                    ConnectionGeneration::new(generation),
                    attempt,
                );
            }
            entry.changed.notify_all();
        })));

        let weak_inner = Arc::downgrade(&self.inner);
        runtime.set_session_binding_handler(Some(Arc::new(
            move |logical_id, generation, session_id| {
                if let Some(inner) = weak_inner.upgrade() {
                    NetworkRuntime { inner }.mark_binding_ready(
                        LogicalSessionId::new(logical_id),
                        ConnectionGeneration::new(generation),
                        session_id,
                    );
                }
            },
        )));

        let weak_inner = Arc::downgrade(&self.inner);
        runtime.set_logical_session_terminal_handler(Some(Arc::new(move |logical_id, error| {
            if let Some(inner) = weak_inner.upgrade() {
                NetworkRuntime { inner }
                    .mark_session_terminal(LogicalSessionId::new(logical_id), error);
            }
        })));

        let weak_inner = Arc::downgrade(&self.inner);
        let endpoint_key = endpoint.clone();
        runtime.set_generation_session_notice_handler(Some(Arc::new(move |generation, notice| {
            if let Some(inner) = weak_inner.upgrade() {
                NetworkRuntime { inner }.handle_session_notice(
                    &endpoint_key,
                    ConnectionGeneration::new(generation),
                    notice,
                );
            }
        })));

        let weak_inner = Arc::downgrade(&self.inner);
        let endpoint_key = endpoint.clone();
        runtime.set_generation_session_data_changed_handler(Some(Arc::new(
            move |generation, notice| {
                if let Some(inner) = weak_inner.upgrade() {
                    NetworkRuntime { inner }.handle_session_data_changed(
                        &endpoint_key,
                        ConnectionGeneration::new(generation),
                        notice,
                    );
                }
            },
        )));
    }
}
