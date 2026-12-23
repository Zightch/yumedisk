use super::*;

impl Endpoint {
    pub(crate) fn ensure_connected(
        self: &Arc<Self>,
    ) -> Result<Arc<Connection>, NetworkClientError> {
        self.ensure_connected_inner(true)
    }

    pub(super) fn ensure_connected_for_recovery(
        self: &Arc<Self>,
    ) -> Result<Arc<Connection>, NetworkClientError> {
        self.ensure_connected_inner(false)
    }

    fn ensure_connected_inner(
        self: &Arc<Self>,
        explicit: bool,
    ) -> Result<Arc<Connection>, NetworkClientError> {
        loop {
            let round_and_leader = {
                let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
                if state.closed {
                    return Err(NetworkClientError::SessionUnavailable);
                }
                if explicit {
                    state.auto_recovery_blocked = false;
                }
                if let Some(current) = state.current.as_ref() {
                    if current.is_alive() {
                        return Ok(Arc::clone(current));
                    }
                    // Do not steal a dead current connection: its `fail`
                    // callback owns loss notification and session recovery.
                    let dead_generation = current.generation;
                    while !state.closed
                        && state.current.as_ref().is_some_and(|current| {
                            current.generation == dead_generation && !current.is_alive()
                        })
                    {
                        state = self.condvar.wait(state).unwrap_or_else(|e| e.into_inner());
                    }
                    None
                } else if let Some(round) = state.active_round.as_ref() {
                    Some((Arc::clone(round), false))
                } else {
                    let round = Arc::new(ConnectRound::new());
                    state.active_round = Some(Arc::clone(&round));
                    Some((round, true))
                }
            };
            let Some((round, is_leader)) = round_and_leader else {
                continue;
            };

            if !is_leader {
                let result = round.wait();
                if let Ok(connection) = &result {
                    if connection.is_alive() {
                        return result;
                    }
                    continue;
                }
                return result;
            }

            // Do not join a previous loss callback here: it may be releasing
            // the last session and waiting for this round to finish.
            let attempt = self.connect_new_connection();
            let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
            let mut fatal_generation = None;
            let result = match attempt {
                Ok(connection) if !state.closed && connection.is_alive() => {
                    state.current = Some(Arc::clone(&connection));
                    state.auto_recovery_blocked = false;
                    Ok(connection)
                }
                Ok(connection) => {
                    let error = if state.closed {
                        NetworkClientError::SessionUnavailable
                    } else {
                        NetworkClientError::Transport("connection closed before publish".to_owned())
                    };
                    drop(state);
                    connection.shutdown_and_join();
                    state = self.state.lock().unwrap_or_else(|e| e.into_inner());
                    Err(error)
                }
                Err(attempt) => {
                    if !state.closed && attempt.error.is_fatal_connection_failure() {
                        state.auto_recovery_blocked = true;
                        state.recovery_requested = false;
                        fatal_generation = Some(attempt.generation);
                    }
                    Err(attempt.error)
                }
            };
            state.active_round = None;
            self.condvar.notify_all();
            drop(state);
            round.publish(result.clone());
            if let (Some(generation), Err(error)) = (fatal_generation, &result) {
                self.on_bootstrap_fatal(generation, error);
            } else if explicit
                && self.runtime.upgrade().is_some_and(|runtime| {
                    !runtime.auto_sessions_waiting_for_endpoint(self).is_empty()
                })
            {
                self.request_recovery();
            }
            return result;
        }
    }

    fn connect_new_connection(self: &Arc<Self>) -> Result<Arc<Connection>, ConnectAttemptError> {
        let generation = {
            let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
            if state.closed {
                return Err(ConnectAttemptError {
                    error: NetworkClientError::SessionUnavailable,
                    generation: state.next_generation,
                });
            }
            let generation = state.next_generation;
            state.next_generation = state.next_generation.saturating_add(1).max(1);
            generation
        };
        let transport = transport::bootstrap_with_budget_cancelled(
            &self.url,
            self.config.bootstrap_budget,
            Some(&self.closing),
        )
        .map_err(|error| ConnectAttemptError { error, generation })?;
        let connection = Connection::start(
            Arc::downgrade(self),
            generation,
            transport,
            self.config.connection.clone(),
        )
        .map_err(|error| ConnectAttemptError { error, generation })?;
        Ok(connection)
    }

    fn on_bootstrap_fatal(self: &Arc<Self>, generation: u64, error: &NetworkClientError) {
        let Some(runtime) = self.runtime.upgrade() else {
            return;
        };
        let reason = NetworkDisconnectReason::Protocol;
        runtime.emit_connection_disconnected(
            self,
            generation,
            NetworkDisconnectDiagnostic {
                reason,
                reason_kind: reason.code(),
                connection: ConnectionDiagnosticSnapshot::default(),
            },
        );
        let sessions = runtime.sessions_for_endpoint(self);
        for session in sessions {
            session.handle_connection_loss(generation, Some(error.clone()));
        }
    }
}
