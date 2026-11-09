//! Handler registration on `GatewayRuntime` plus the notice dispatch helpers
//! that fan a connection event out to the currently installed handlers.

use std::sync::Arc;
use std::sync::TryLockError;
use std::sync::Weak;

use crate::connection_authenticator::AuthCredentials;
use crate::error::NetworkClientError;
use crate::gateway_connection::GatewayConnection;
use crate::protocol_client::SessionCloseNotice;
use crate::session_describer::SessionMetadata;

use super::GatewayRuntime;
use super::RECONNECT_STATE_RECONNECTING;
use super::coordinator::ReconnectCoordinator;
use super::runtime::RuntimeSnapshot;
use super::session::ReconnectSession;

type GenerationHandler = Arc<dyn Fn(u64) + Send + Sync>;
type RecoveryHandler = Arc<dyn Fn(u64, u64) + Send + Sync>;
type SessionBindingHandler = Arc<dyn Fn(u64, u64, u64) + Send + Sync>;
type LogicalSessionTerminalHandler = Arc<dyn Fn(u64, NetworkClientError) + Send + Sync>;
type GenerationSessionNoticeHandler = Arc<dyn Fn(u64, SessionCloseNotice) + Send + Sync>;
type GenerationSessionDataChangedHandler =
    Arc<dyn Fn(u64, crate::protocol_client::SessionDataChangedNotice) + Send + Sync>;

#[derive(Clone, Default)]
pub(super) struct RuntimeHandlers {
    pub(super) session_notice: Option<Arc<dyn Fn(SessionCloseNotice) + Send + Sync>>,
    pub(super) session_data_changed:
        Option<Arc<dyn Fn(crate::protocol_client::SessionDataChangedNotice) + Send + Sync>>,
    pub(super) session_terminal: Option<Arc<dyn Fn(u64, NetworkClientError) + Send + Sync>>,
    pub(super) disconnect: Option<Arc<dyn Fn() + Send + Sync>>,
    pub(super) disconnect_observer:
        Option<Arc<dyn Fn(crate::diagnostics::NetworkDisconnectDiagnostic) + Send + Sync>>,
    pub(super) connection_online: Option<GenerationHandler>,
    pub(super) connection_offline: Option<GenerationHandler>,
    pub(super) connection_recovering: Option<RecoveryHandler>,
    pub(super) session_binding_ready: Option<SessionBindingHandler>,
    pub(super) logical_session_terminal: Option<LogicalSessionTerminalHandler>,
    pub(super) generation_session_notice: Option<GenerationSessionNoticeHandler>,
    pub(super) generation_session_data_changed: Option<GenerationSessionDataChangedHandler>,
}

impl GatewayRuntime {
    pub fn set_session_notice_handler(
        &self,
        handler: Option<Arc<dyn Fn(SessionCloseNotice) + Send + Sync>>,
    ) {
        self.inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .session_notice = handler;
        self.apply_handlers_to_live_connections();
    }

    pub fn set_session_data_changed_handler(
        &self,
        handler: Option<
            Arc<dyn Fn(crate::protocol_client::SessionDataChangedNotice) + Send + Sync>,
        >,
    ) {
        self.inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .session_data_changed = handler;
        self.apply_handlers_to_live_connections();
    }

    pub fn set_session_terminal_handler(
        &self,
        handler: Option<Arc<dyn Fn(u64, NetworkClientError) + Send + Sync>>,
    ) {
        self.inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .session_terminal = handler;
    }

    pub fn set_disconnect_handler(&self, handler: Option<Arc<dyn Fn() + Send + Sync>>) {
        self.inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .disconnect = handler;
        self.apply_handlers_to_live_connections();
    }

    pub fn set_disconnect_observer(
        &self,
        observer: Option<
            Arc<dyn Fn(crate::diagnostics::NetworkDisconnectDiagnostic) + Send + Sync>,
        >,
    ) {
        self.inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .disconnect_observer = observer;
        self.apply_handlers_to_live_connections();
    }

    pub(crate) fn set_connection_online_handler(&self, handler: Option<GenerationHandler>) {
        self.inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .connection_online = handler;
    }

    pub(crate) fn set_connection_offline_handler(&self, handler: Option<GenerationHandler>) {
        self.inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .connection_offline = handler;
    }

    pub(crate) fn set_connection_recovering_handler(&self, handler: Option<RecoveryHandler>) {
        self.inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .connection_recovering = handler;
    }

    pub(crate) fn set_session_binding_handler(&self, handler: Option<SessionBindingHandler>) {
        self.inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .session_binding_ready = handler;
    }

    pub(crate) fn set_logical_session_terminal_handler(
        &self,
        handler: Option<LogicalSessionTerminalHandler>,
    ) {
        self.inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .logical_session_terminal = handler;
    }

    pub(crate) fn set_generation_session_notice_handler(
        &self,
        handler: Option<GenerationSessionNoticeHandler>,
    ) {
        self.inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .generation_session_notice = handler;
        self.apply_handlers_to_live_connections();
    }

    pub(crate) fn set_generation_session_data_changed_handler(
        &self,
        handler: Option<GenerationSessionDataChangedHandler>,
    ) {
        self.inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .generation_session_data_changed = handler;
        self.apply_handlers_to_live_connections();
    }

    pub(crate) fn register_session_with_logical_id(
        &self,
        logical_session_id: u64,
        connection: Arc<GatewayConnection>,
        session_id: u64,
        credentials: AuthCredentials,
        compact_versions: Vec<u16>,
        expected_metadata: SessionMetadata,
    ) -> Result<Arc<ReconnectSession>, NetworkClientError> {
        self.ensure_reconnect_coordinator().register_session(
            logical_session_id,
            connection,
            session_id,
            credentials,
            compact_versions,
            expected_metadata,
        )
    }

    pub(crate) fn ensure_reconnect_coordinator(&self) -> Arc<ReconnectCoordinator> {
        let mut slot = self
            .inner
            .reconnect_coordinator
            .lock()
            .expect("gateway reconnect coordinator poisoned");
        if let Some(coordinator) = slot.as_ref().and_then(Weak::upgrade) {
            return coordinator;
        }
        let coordinator = ReconnectCoordinator::new(self.clone());
        *slot = Some(Arc::downgrade(&coordinator));
        coordinator
    }

    pub(super) fn notify_session_terminal(&self, session_id: u64, error: NetworkClientError) {
        let handler = self
            .inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .session_terminal
            .clone();
        if let Some(handler) = handler {
            handler(session_id, error);
        }
    }

    pub(super) fn notify_connection_online(&self, generation: u64) {
        let handler = self
            .inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .connection_online
            .clone();
        if let Some(handler) = handler {
            handler(generation);
        }
    }

    pub(super) fn notify_connection_offline(&self, generation: u64) {
        let handler = self
            .inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .connection_offline
            .clone();
        if let Some(handler) = handler {
            handler(generation);
        }
    }

    pub(super) fn notify_connection_recovering(&self, generation: u64, attempt: u64) {
        let handler = self
            .inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .connection_recovering
            .clone();
        if let Some(handler) = handler {
            handler(generation, attempt);
        }
    }

    pub(super) fn notify_session_binding_ready(
        &self,
        logical_session_id: u64,
        generation: u64,
        session_id: u64,
    ) {
        let handler = self
            .inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .session_binding_ready
            .clone();
        if let Some(handler) = handler {
            handler(logical_session_id, generation, session_id);
        }
    }

    pub(super) fn notify_logical_session_terminal(
        &self,
        logical_session_id: u64,
        error: NetworkClientError,
    ) {
        let handler = self
            .inner
            .handlers
            .lock()
            .expect("gateway runtime handlers poisoned")
            .logical_session_terminal
            .clone();
        if let Some(handler) = handler {
            handler(logical_session_id, error);
        }
    }

    pub(crate) fn runtime_snapshot(&self) -> RuntimeSnapshot {
        match self.inner.state.try_lock() {
            Ok(state) => RuntimeSnapshot::from_state(&state),
            Err(TryLockError::WouldBlock) => RuntimeSnapshot::default(),
            Err(TryLockError::Poisoned(error)) => RuntimeSnapshot::from_state(&error.into_inner()),
        }
    }

    pub(crate) fn connection_attempt_state(&self) -> (u64, bool) {
        let state = self.inner.state.lock().expect("gateway runtime poisoned");
        (
            state.attempt_count,
            state.phase == RECONNECT_STATE_RECONNECTING,
        )
    }

    pub(crate) fn connection_attempt_failure_after(
        &self,
        observed_attempt: u64,
        observed_attempt_active: bool,
    ) -> Option<NetworkClientError> {
        let state = self.inner.state.lock().expect("gateway runtime poisoned");
        state
            .last_attempt_failure
            .as_ref()
            .filter(|(attempt, _)| {
                *attempt > observed_attempt
                    || (observed_attempt_active && *attempt == observed_attempt)
            })
            .map(|(_, error)| error.clone())
    }
}

pub(super) fn apply_session_handlers(
    connection: &Arc<GatewayConnection>,
    generation: u64,
    handlers: &RuntimeHandlers,
) {
    let raw_notice = handlers.session_notice.clone();
    let generation_notice = handlers.generation_session_notice.clone();
    connection.set_session_notice_handler(
        (raw_notice.is_some() || generation_notice.is_some()).then(|| {
            Arc::new(move |notice: SessionCloseNotice| {
                if let Some(handler) = &generation_notice {
                    handler(generation, notice.clone());
                }
                if let Some(handler) = &raw_notice {
                    handler(notice);
                }
            }) as Arc<dyn Fn(SessionCloseNotice) + Send + Sync>
        }),
    );

    let raw_data_changed = handlers.session_data_changed.clone();
    let generation_data_changed = handlers.generation_session_data_changed.clone();
    connection.set_session_data_changed_handler(
        (raw_data_changed.is_some() || generation_data_changed.is_some()).then(|| {
            Arc::new(
                move |notice: crate::protocol_client::SessionDataChangedNotice| {
                    if let Some(handler) = &generation_data_changed {
                        handler(generation, notice.clone());
                    }
                    if let Some(handler) = &raw_data_changed {
                        handler(notice);
                    }
                },
            )
                as Arc<dyn Fn(crate::protocol_client::SessionDataChangedNotice) + Send + Sync>
        }),
    );
}
