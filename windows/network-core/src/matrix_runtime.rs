//! Host-independent connection/session coordination primitives.
//!
//! This module deliberately contains no protocol or UI policy.  It provides
//! the single versioned state boundary used by host adapters while the
//! physical transport and logical session implementations remain separate.

use std::collections::BTreeMap;

use crate::server_url::ServerUrl;

#[derive(Debug, Clone, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct EndpointKey(String);

impl EndpointKey {
    pub fn new(server_url: &ServerUrl) -> Self {
        Self(server_url.as_str().to_owned())
    }

    pub(crate) fn from_canonical(value: String) -> Self {
        Self(value)
    }

    pub fn as_str(&self) -> &str {
        &self.0
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct LogicalSessionId(u64);

impl LogicalSessionId {
    pub const fn new(value: u64) -> Self {
        Self(value)
    }

    pub const fn get(self) -> u64 {
        self.0
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct SessionRevision(u64);

impl SessionRevision {
    pub const fn initial() -> Self {
        Self(1)
    }

    pub const fn get(self) -> u64 {
        self.0
    }

    pub const fn next(self) -> Self {
        Self(self.0.saturating_add(1))
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct ConnectionGeneration(u64);

impl ConnectionGeneration {
    pub const fn new(value: u64) -> Self {
        Self(value)
    }

    pub const fn get(self) -> u64 {
        self.0
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct ConnectionAttemptId(u64);

impl ConnectionAttemptId {
    pub const fn new(value: u64) -> Self {
        Self(value)
    }

    pub const fn get(self) -> u64 {
        self.0
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ReconnectPolicy {
    Disabled,
    Auto,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum DesiredState {
    Open,
    Closed,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum EndpointPhase {
    Offline,
    Connecting(ConnectionAttemptId),
    Online(ConnectionGeneration),
    OneShotReconnecting(ConnectionAttemptId),
    AutoReconnecting(ConnectionAttemptId),
    Closing,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum SessionPhase {
    Detached,
    WaitingConnection,
    Authenticating(ConnectionGeneration),
    Opening(ConnectionGeneration),
    Describing(ConnectionGeneration),
    Ready(ConnectionGeneration),
    RetryWaiting,
    Closing,
    Terminal,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct SessionBinding {
    pub generation: ConnectionGeneration,
    pub wire_session_id: u64,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct LogicalSessionState {
    pub id: LogicalSessionId,
    pub endpoint: EndpointKey,
    pub desired: DesiredState,
    pub reconnect: ReconnectPolicy,
    pub revision: SessionRevision,
    pub phase: SessionPhase,
    pub binding: Option<SessionBinding>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct EndpointState {
    pub key: EndpointKey,
    pub phase: EndpointPhase,
    pub sessions: Vec<LogicalSessionId>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum MatrixEvent {
    ConnectionOnline {
        endpoint: EndpointKey,
        generation: ConnectionGeneration,
    },
    ConnectionOffline {
        endpoint: EndpointKey,
        generation: ConnectionGeneration,
    },
    ConnectionRecovering {
        endpoint: EndpointKey,
        generation: ConnectionGeneration,
        attempt: ConnectionAttemptId,
    },
    SessionBindingLost {
        session: LogicalSessionId,
        revision: SessionRevision,
        generation: ConnectionGeneration,
    },
    SessionBindingReady {
        session: LogicalSessionId,
        revision: SessionRevision,
        generation: ConnectionGeneration,
        wire_session_id: u64,
    },
    SessionTerminal {
        session: LogicalSessionId,
        revision: SessionRevision,
    },
}

#[derive(Debug, Default)]
pub struct MatrixRuntime {
    endpoints: BTreeMap<EndpointKey, EndpointState>,
    sessions: BTreeMap<LogicalSessionId, LogicalSessionState>,
}

impl MatrixRuntime {
    pub(crate) fn endpoint_states(&self) -> Vec<EndpointState> {
        self.endpoints.values().cloned().collect()
    }

    pub(crate) fn session_states(&self) -> Vec<LogicalSessionState> {
        self.sessions.values().cloned().collect()
    }
    pub fn ensure_endpoint(&mut self, endpoint: EndpointKey) {
        self.endpoints
            .entry(endpoint.clone())
            .or_insert_with(|| EndpointState {
                key: endpoint,
                phase: EndpointPhase::Offline,
                sessions: Vec::new(),
            });
    }

    pub fn register_session(
        &mut self,
        id: LogicalSessionId,
        endpoint: EndpointKey,
        reconnect: ReconnectPolicy,
    ) -> Result<SessionRevision, MatrixError> {
        if self.sessions.contains_key(&id) {
            return Err(MatrixError::DuplicateSession(id));
        }
        let revision = SessionRevision::initial();
        self.ensure_endpoint(endpoint.clone());
        self.endpoints
            .get_mut(&endpoint)
            .expect("endpoint ensured above")
            .sessions
            .push(id);
        let phase = self
            .endpoints
            .get(&endpoint)
            .and_then(|state| match state.phase {
                EndpointPhase::Online(generation) => Some(SessionPhase::Authenticating(generation)),
                _ => None,
            })
            .unwrap_or(SessionPhase::WaitingConnection);
        self.sessions.insert(
            id,
            LogicalSessionState {
                id,
                endpoint,
                desired: DesiredState::Open,
                reconnect,
                revision,
                phase,
                binding: None,
            },
        );
        Ok(revision)
    }

    pub fn set_endpoint_phase(&mut self, endpoint: &EndpointKey, phase: EndpointPhase) {
        if let Some(state) = self.endpoints.get_mut(endpoint) {
            state.phase = phase;
        }
    }

    pub fn apply(&mut self, event: MatrixEvent) -> Result<(), MatrixError> {
        match event {
            MatrixEvent::ConnectionOnline {
                endpoint,
                generation,
            } => {
                let state = self
                    .endpoints
                    .get_mut(&endpoint)
                    .ok_or_else(|| MatrixError::UnknownEndpoint(endpoint.clone()))?;
                state.phase = EndpointPhase::Online(generation);
                for id in &state.sessions {
                    if let Some(session) = self.sessions.get_mut(id)
                        && session.desired == DesiredState::Open
                        && session.binding.is_none()
                    {
                        session.phase = SessionPhase::Authenticating(generation);
                    }
                }
            }
            MatrixEvent::ConnectionOffline {
                endpoint,
                generation,
            } => {
                let state = self
                    .endpoints
                    .get_mut(&endpoint)
                    .ok_or_else(|| MatrixError::UnknownEndpoint(endpoint.clone()))?;
                if state.phase != EndpointPhase::Online(generation) {
                    return Ok(());
                }
                state.phase = EndpointPhase::Offline;
                for id in &state.sessions {
                    if let Some(session) = self.sessions.get_mut(id)
                        && session
                            .binding
                            .is_some_and(|binding| binding.generation == generation)
                    {
                        session.binding = None;
                        if session.desired == DesiredState::Open {
                            session.phase = SessionPhase::WaitingConnection;
                        }
                    }
                }
            }
            MatrixEvent::ConnectionRecovering {
                endpoint,
                generation,
                attempt,
            } => {
                let state = self
                    .endpoints
                    .get_mut(&endpoint)
                    .ok_or_else(|| MatrixError::UnknownEndpoint(endpoint.clone()))?;
                if !matches!(
                    state.phase,
                    EndpointPhase::Online(current) if current == generation
                ) && !matches!(state.phase, EndpointPhase::Offline)
                {
                    return Ok(());
                }
                state.phase = EndpointPhase::AutoReconnecting(attempt);
                for id in &state.sessions {
                    if let Some(session) = self.sessions.get_mut(id)
                        && session
                            .binding
                            .is_some_and(|binding| binding.generation == generation)
                    {
                        session.binding = None;
                        if session.desired == DesiredState::Open {
                            session.phase = SessionPhase::WaitingConnection;
                        }
                    }
                }
            }
            MatrixEvent::SessionBindingLost {
                session,
                revision,
                generation,
            } => {
                let state = self
                    .sessions
                    .get_mut(&session)
                    .ok_or(MatrixError::UnknownSession(session))?;
                if state.revision != revision {
                    return Err(MatrixError::StaleSession { session, revision });
                }
                if state
                    .binding
                    .is_some_and(|binding| binding.generation == generation)
                {
                    state.binding = None;
                    if state.desired == DesiredState::Open {
                        state.phase = SessionPhase::WaitingConnection;
                    }
                }
            }
            MatrixEvent::SessionBindingReady {
                session,
                revision,
                generation,
                wire_session_id,
            } => {
                let state = self
                    .sessions
                    .get_mut(&session)
                    .ok_or(MatrixError::UnknownSession(session))?;
                if state.revision != revision || state.desired != DesiredState::Open {
                    return Err(MatrixError::StaleSession { session, revision });
                }
                let endpoint = self
                    .endpoints
                    .get(&state.endpoint)
                    .ok_or_else(|| MatrixError::UnknownEndpoint(state.endpoint.clone()))?;
                if endpoint.phase != EndpointPhase::Online(generation) {
                    return Err(MatrixError::StaleGeneration {
                        session,
                        generation,
                    });
                }
                state.binding = Some(SessionBinding {
                    generation,
                    wire_session_id,
                });
                state.phase = SessionPhase::Ready(generation);
            }
            MatrixEvent::SessionTerminal { session, revision } => {
                let state = self
                    .sessions
                    .get_mut(&session)
                    .ok_or(MatrixError::UnknownSession(session))?;
                if state.revision != revision {
                    return Err(MatrixError::StaleSession { session, revision });
                }
                state.binding = None;
                state.phase = SessionPhase::Terminal;
            }
        }
        Ok(())
    }

    pub fn close_session(&mut self, id: LogicalSessionId) -> Result<SessionRevision, MatrixError> {
        let state = self
            .sessions
            .get_mut(&id)
            .ok_or(MatrixError::UnknownSession(id))?;
        state.revision = state.revision.next();
        state.desired = DesiredState::Closed;
        state.binding = None;
        state.phase = SessionPhase::Closing;
        Ok(state.revision)
    }

    pub fn remove_session(&mut self, id: LogicalSessionId) -> Result<(), MatrixError> {
        let state = self
            .sessions
            .remove(&id)
            .ok_or(MatrixError::UnknownSession(id))?;
        if let Some(endpoint) = self.endpoints.get_mut(&state.endpoint) {
            endpoint.sessions.retain(|candidate| *candidate != id);
        }
        // Endpoint lifetime is owned by the transport runtime. Keep the
        // matrix entry until release_endpoint_if_idle observes that the
        // physical endpoint is no longer retained by a session or lease.
        Ok(())
    }

    pub fn session(&self, id: LogicalSessionId) -> Option<&LogicalSessionState> {
        self.sessions.get(&id)
    }

    pub fn endpoint(&self, key: &EndpointKey) -> Option<&EndpointState> {
        self.endpoints.get(key)
    }

    pub fn remove_endpoint_if_idle(&mut self, key: &EndpointKey) -> bool {
        let idle = self
            .endpoints
            .get(key)
            .is_some_and(|endpoint| endpoint.sessions.is_empty());
        if idle {
            self.endpoints.remove(key);
        }
        idle
    }

    pub fn logical_session_for_binding(
        &self,
        endpoint: &EndpointKey,
        generation: ConnectionGeneration,
        wire_session_id: u64,
    ) -> Option<LogicalSessionId> {
        let endpoint = self.endpoints.get(endpoint)?;
        endpoint.sessions.iter().copied().find(|session_id| {
            self.sessions.get(session_id).is_some_and(|session| {
                session.binding.is_some_and(|binding| {
                    binding.generation == generation && binding.wire_session_id == wire_session_id
                })
            })
        })
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum MatrixError {
    DuplicateSession(LogicalSessionId),
    UnknownSession(LogicalSessionId),
    UnknownEndpoint(EndpointKey),
    StaleSession {
        session: LogicalSessionId,
        revision: SessionRevision,
    },
    StaleGeneration {
        session: LogicalSessionId,
        generation: ConnectionGeneration,
    },
}

#[cfg(test)]
mod tests {
    use super::*;

    fn endpoint() -> EndpointKey {
        EndpointKey("zydn://example.test:9736".to_owned())
    }

    #[test]
    fn one_endpoint_can_serve_independent_sessions() {
        let mut runtime = MatrixRuntime::default();
        runtime
            .register_session(LogicalSessionId::new(1), endpoint(), ReconnectPolicy::Auto)
            .unwrap();
        runtime
            .register_session(
                LogicalSessionId::new(2),
                endpoint(),
                ReconnectPolicy::Disabled,
            )
            .unwrap();
        runtime.set_endpoint_phase(
            &endpoint(),
            EndpointPhase::Online(ConnectionGeneration::new(1)),
        );
        runtime
            .apply(MatrixEvent::ConnectionOnline {
                endpoint: endpoint(),
                generation: ConnectionGeneration::new(1),
            })
            .unwrap();
        assert_eq!(runtime.endpoint(&endpoint()).unwrap().sessions.len(), 2);
        assert_eq!(
            runtime.session(LogicalSessionId::new(1)).unwrap().phase,
            SessionPhase::Authenticating(ConnectionGeneration::new(1))
        );
        assert_eq!(
            runtime.session(LogicalSessionId::new(2)).unwrap().reconnect,
            ReconnectPolicy::Disabled
        );
    }

    #[test]
    fn old_generation_and_old_revision_are_rejected() {
        let mut runtime = MatrixRuntime::default();
        let id = LogicalSessionId::new(1);
        let key = endpoint();
        let revision = runtime
            .register_session(id, key.clone(), ReconnectPolicy::Auto)
            .unwrap();
        runtime
            .apply(MatrixEvent::ConnectionOnline {
                endpoint: key.clone(),
                generation: ConnectionGeneration::new(2),
            })
            .unwrap();
        assert_eq!(
            runtime.apply(MatrixEvent::SessionBindingReady {
                session: id,
                revision,
                generation: ConnectionGeneration::new(1),
                wire_session_id: 9
            }),
            Err(MatrixError::StaleGeneration {
                session: id,
                generation: ConnectionGeneration::new(1)
            })
        );
        let new_revision = runtime.close_session(id).unwrap();
        assert_ne!(revision, new_revision);
        assert!(matches!(
            runtime.apply(MatrixEvent::SessionBindingReady {
                session: id,
                revision,
                generation: ConnectionGeneration::new(2),
                wire_session_id: 10
            }),
            Err(MatrixError::StaleSession { .. })
        ));
    }

    #[test]
    fn old_disconnect_does_not_touch_new_generation() {
        let mut runtime = MatrixRuntime::default();
        let id = LogicalSessionId::new(1);
        let key = endpoint();
        let revision = runtime
            .register_session(id, key.clone(), ReconnectPolicy::Auto)
            .unwrap();
        runtime
            .apply(MatrixEvent::ConnectionOnline {
                endpoint: key.clone(),
                generation: ConnectionGeneration::new(2),
            })
            .unwrap();
        runtime
            .apply(MatrixEvent::SessionBindingReady {
                session: id,
                revision,
                generation: ConnectionGeneration::new(2),
                wire_session_id: 11,
            })
            .unwrap();
        runtime
            .apply(MatrixEvent::ConnectionOffline {
                endpoint: key,
                generation: ConnectionGeneration::new(1),
            })
            .unwrap();
        assert_eq!(
            runtime.session(id).unwrap().phase,
            SessionPhase::Ready(ConnectionGeneration::new(2))
        );
    }

    #[test]
    fn binding_lookup_rejects_stale_generation_even_when_wire_id_is_reused() {
        let mut runtime = MatrixRuntime::default();
        let id = LogicalSessionId::new(1);
        let key = endpoint();
        let revision = runtime
            .register_session(id, key.clone(), ReconnectPolicy::Auto)
            .unwrap();
        runtime
            .apply(MatrixEvent::ConnectionOnline {
                endpoint: key.clone(),
                generation: ConnectionGeneration::new(2),
            })
            .unwrap();
        runtime
            .apply(MatrixEvent::SessionBindingReady {
                session: id,
                revision,
                generation: ConnectionGeneration::new(2),
                wire_session_id: 11,
            })
            .unwrap();

        assert_eq!(
            runtime.logical_session_for_binding(&key, ConnectionGeneration::new(2), 11),
            Some(id)
        );
        assert_eq!(
            runtime.logical_session_for_binding(&key, ConnectionGeneration::new(1), 11),
            None
        );
    }

    #[test]
    fn idle_endpoint_can_be_removed_but_session_endpoint_is_retained() {
        let mut runtime = MatrixRuntime::default();
        let key = endpoint();
        runtime.ensure_endpoint(key.clone());

        assert!(runtime.remove_endpoint_if_idle(&key));
        assert!(runtime.endpoint(&key).is_none());

        runtime
            .register_session(LogicalSessionId::new(1), key.clone(), ReconnectPolicy::Auto)
            .unwrap();
        assert!(!runtime.remove_endpoint_if_idle(&key));
        assert!(runtime.endpoint(&key).is_some());
    }

    #[test]
    fn removing_last_session_retains_endpoint_until_explicit_idle_cleanup() {
        let mut runtime = MatrixRuntime::default();
        let key = endpoint();
        runtime
            .register_session(LogicalSessionId::new(1), key.clone(), ReconnectPolicy::Auto)
            .unwrap();

        runtime.remove_session(LogicalSessionId::new(1)).unwrap();

        assert!(runtime.endpoint(&key).is_some());
        assert!(runtime.remove_endpoint_if_idle(&key));
        assert!(runtime.endpoint(&key).is_none());
    }
}
