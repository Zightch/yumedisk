use super::*;

impl Connection {
    pub(crate) fn fail(self: &Arc<Self>, reason: NetworkDisconnectReason, detail: &str) {
        let error = match reason {
            NetworkDisconnectReason::Protocol => NetworkClientError::Protocol(detail.to_owned()),
            _ => NetworkClientError::Transport(detail.to_owned()),
        };
        self.fail_with_error(reason, error);
    }

    pub(super) fn fail_with_error(
        self: &Arc<Self>,
        reason: NetworkDisconnectReason,
        error: NetworkClientError,
    ) {
        if self
            .closed
            .compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire)
            .is_err()
        {
            return;
        }
        // Completing pending requests can release the last opening session.
        // Keep this endpoint registered until its loss callback has run.
        let endpoint = self.endpoint.upgrade();
        let _cleanup = endpoint.as_ref().map(Endpoint::begin_cleanup);
        let snapshot = self.diagnostic_snapshot();
        self.fail_pending(error.clone());
        self.close_queues();
        self.wake();
        #[cfg(feature = "test-support")]
        if let Some(flag) = self.config.before_loss_callback_pause.as_ref() {
            while flag.load(Ordering::Acquire) {
                std::thread::sleep(Duration::from_millis(2));
            }
        }
        if let Some(endpoint) = endpoint {
            endpoint.on_connection_lost(self, reason, snapshot, error);
        }
    }

    fn fail_pending(&self, error: NetworkClientError) {
        let failed: Vec<PendingRequest> = {
            let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
            state.wire_sessions.clear();
            state.auth_grants.clear();
            state.heartbeat_request_id = 0;
            state.heartbeat_sent_at = None;
            state.heartbeat_deadline = None;
            state.pending.drain().map(|(_, pending)| pending).collect()
        };
        for pending in failed {
            if let Some(completion) = pending.completion {
                let _ = completion.send(Err(error.clone()));
            }
        }
    }

    pub(super) fn close_queues(&self) {
        self.queues
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .close();
        self.queue_cv.notify_all();
    }

    pub(crate) fn shutdown_and_join(&self) {
        if self
            .closed
            .compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire)
            .is_ok()
        {
            self.fail_pending(NetworkClientError::Transport(
                "connection closed".to_owned(),
            ));
            self.close_queues();
            self.wake();
        }
        self.join_threads();
    }

    pub(crate) fn join_threads(&self) {
        let current = std::thread::current().id();
        let handles: Vec<JoinHandle<()>> = {
            let mut threads = self.threads.lock().unwrap_or_else(|e| e.into_inner());
            threads
                .drain(..)
                .filter(|handle| handle.thread().id() != current)
                .collect()
        };
        for handle in handles {
            let _ = handle.join();
        }
    }
}
