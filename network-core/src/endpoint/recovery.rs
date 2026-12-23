use super::*;

impl Endpoint {
    pub(crate) fn on_connection_lost(
        self: &Arc<Self>,
        connection: &Arc<Connection>,
        reason: NetworkDisconnectReason,
        diagnostic: ConnectionDiagnosticSnapshot,
        error: NetworkClientError,
    ) {
        let fatal = error.is_fatal_connection_failure();
        let matched = {
            let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
            if state.closed {
                false
            } else if state
                .current
                .as_ref()
                .is_some_and(|current| Arc::ptr_eq(current, connection))
            {
                state.current = None;
                state.retired_connections.push(Arc::clone(connection));
                if fatal {
                    state.auto_recovery_blocked = true;
                    state.recovery_requested = false;
                }
                self.condvar.notify_all();
                true
            } else {
                false
            }
        };
        if !matched {
            return;
        }
        let Some(runtime) = self.runtime.upgrade() else {
            return;
        };
        runtime.emit_connection_disconnected(
            self,
            connection.generation,
            NetworkDisconnectDiagnostic {
                reason,
                reason_kind: reason.code(),
                connection: diagnostic,
            },
        );
        let sessions = runtime.sessions_for_endpoint(self);
        for session in sessions {
            if fatal {
                session.handle_connection_loss(connection.generation, Some(error.clone()));
            } else {
                session.handle_connection_loss(connection.generation, None);
            }
        }
        // The last lease or session cleanup owns idle reclamation.
        if !fatal
            && (self.lease_count() > 0
                || !runtime.auto_sessions_waiting_for_endpoint(self).is_empty())
        {
            self.request_recovery();
        }
        if !self.is_closed() {
            self.reap_retired_connections();
        }
    }

    pub(crate) fn handle_gateway_shutdown(self: &Arc<Self>, generation: u64) {
        let connection = {
            let state = self.state.lock().unwrap_or_else(|e| e.into_inner());
            if state.closed {
                return;
            }
            state
                .current
                .as_ref()
                .filter(|connection| connection.generation == generation && connection.is_alive())
                .cloned()
        };
        if let Some(connection) = connection {
            connection.fail(NetworkDisconnectReason::GatewayShutdown, "gateway shutdown");
        }
    }

    pub(crate) fn request_recovery(self: &Arc<Self>) {
        Self::join_handles(self.take_finished_recovery_handles());
        let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
        if state.closed || state.auto_recovery_blocked {
            return;
        }
        if state.recovery_running {
            state.recovery_requested = true;
            self.condvar.notify_all();
            return;
        }
        // Never recover inline: the requester may be the response dispatcher
        // or hold the control permit that the new handshake needs.
        let spawn = || {
            #[cfg(feature = "test-support")]
            if self
                .config
                .fail_next_recovery_spawns
                .as_ref()
                .is_some_and(|remaining| {
                    remaining
                        .try_update(Ordering::AcqRel, Ordering::Acquire, |n| n.checked_sub(1))
                        .is_ok()
                })
            {
                return Err(std::io::Error::other("injected recovery spawn failure"));
            }
            let endpoint = Arc::clone(self);
            crate::threads::spawn(format!("nc-recovery-{}", self.url.port()), move || {
                recovery_loop(endpoint)
            })
        };
        state.recovery_requested = false;
        match spawn().or_else(|_| spawn()) {
            Ok(handle) => {
                state.recovery_running = true;
                state.recovery_handles.push(handle);
            }
            Err(err) => {
                drop(state);
                if let Some(runtime) = self.runtime.upgrade() {
                    let error =
                        NetworkClientError::Transport(format!("cannot start recovery: {err}"));
                    for session in runtime.auto_sessions_waiting_for_endpoint(self) {
                        session.terminate(error.clone());
                    }
                }
            }
        }
    }

    fn wait_backoff(&self, duration: Duration) -> bool {
        let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
        if state.closed || state.auto_recovery_blocked {
            return false;
        }
        let (guard, _) = self
            .condvar
            .wait_timeout(state, duration)
            .unwrap_or_else(|e| e.into_inner());
        state = guard;
        !state.closed && !state.auto_recovery_blocked
    }

    pub(crate) fn shutdown_and_join(&self) {
        self.closing.store(true, Ordering::Release);
        {
            let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
            state.closed = true;
            state.auto_recovery_blocked = true;
            state.recovery_requested = false;
            self.condvar.notify_all();
            while state.active_round.is_some() {
                state = self.condvar.wait(state).unwrap_or_else(|e| e.into_inner());
            }
        }
        let (current, retired, recovery_handles) = {
            let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
            self.condvar.notify_all();
            (
                state.current.take(),
                std::mem::take(&mut state.retired_connections),
                std::mem::take(&mut state.recovery_handles),
            )
        };
        if let Some(connection) = current {
            connection.shutdown_and_join();
        }
        for connection in retired {
            connection.shutdown_and_join();
        }
        Self::join_handles(recovery_handles);
    }
}

fn recovery_loop(endpoint: Arc<Endpoint>) {
    let mut backoff = endpoint.config.reconnect_backoff_initial;
    loop {
        if endpoint.is_closed() || endpoint.is_auto_recovery_blocked() {
            break;
        }
        let Some(runtime) = endpoint.runtime.upgrade() else {
            break;
        };
        let waiting = runtime.auto_sessions_waiting_for_endpoint(&endpoint);
        let leases = endpoint.lease_count();
        let connected = endpoint.current_connection().is_some();
        if waiting.is_empty() && (leases == 0 || connected) {
            let mut state = endpoint.state.lock().unwrap_or_else(|e| e.into_inner());
            if state.closed || state.auto_recovery_blocked {
                break;
            }
            if state.recovery_requested {
                state.recovery_requested = false;
                drop(state);
                continue;
            }
            state.recovery_running = false;
            return;
        }
        match endpoint.ensure_connected_for_recovery() {
            Ok(connection) => {
                let mut retry_requested = false;
                let mut connection_lost = false;
                for session in waiting {
                    if endpoint.is_closed() || endpoint.is_auto_recovery_blocked() {
                        break;
                    }
                    match session.restore_on_connection(&connection) {
                        RestoreOutcome::Ready
                        | RestoreOutcome::Closed
                        | RestoreOutcome::Terminal => {}
                        RestoreOutcome::Retry => {
                            retry_requested = true;
                        }
                        RestoreOutcome::ConnectionLost => {
                            retry_requested = true;
                            connection_lost = true;
                            break;
                        }
                    }
                }
                if endpoint.is_closed() || endpoint.is_auto_recovery_blocked() {
                    break;
                }
                if connection_lost || retry_requested {
                    if !endpoint.wait_backoff(backoff) {
                        break;
                    }
                    backoff = (backoff * 2).min(endpoint.config.reconnect_backoff_max);
                } else {
                    backoff = endpoint.config.reconnect_backoff_initial;
                }
            }
            Err(_) => {
                if endpoint.is_closed() || endpoint.is_auto_recovery_blocked() {
                    break;
                }
                if !endpoint.wait_backoff(backoff) {
                    break;
                }
                backoff = (backoff * 2).min(endpoint.config.reconnect_backoff_max);
            }
        }
    }
    let mut state = endpoint.state.lock().unwrap_or_else(|e| e.into_inner());
    state.recovery_running = false;
    let rerun = state.recovery_requested && !state.closed && !state.auto_recovery_blocked;
    state.recovery_requested = false;
    drop(state);
    if rerun {
        endpoint.request_recovery();
    }
}
