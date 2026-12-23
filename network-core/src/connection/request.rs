use super::*;

impl Connection {
    fn enqueue_now(&self, queued: QueuedFrame) -> Result<(), NetworkClientError> {
        {
            let mut queues = self.queues.lock().unwrap_or_else(|e| e.into_inner());
            if self.closed.load(Ordering::Acquire) || queues.closed {
                return Err(NetworkClientError::Transport(
                    "connection closed".to_owned(),
                ));
            }
            if queues.try_enqueue(queued).is_err() {
                return Err(NetworkClientError::Transport(
                    "outbound queue is full".to_owned(),
                ));
            }
        }
        self.wake();
        Ok(())
    }

    fn enqueue_with_wait(
        &self,
        queued: QueuedFrame,
        deadline: Option<Instant>,
        cancel: Option<&AtomicBool>,
    ) -> Result<(), NetworkClientError> {
        let request_id = queued.request_id;
        let mut frame = Some(queued);
        let mut queues = self.queues.lock().unwrap_or_else(|e| e.into_inner());
        loop {
            if cancel.is_some_and(|flag| flag.load(Ordering::Acquire)) {
                return Err(NetworkClientError::SessionUnavailable);
            }
            if self.closed.load(Ordering::Acquire) || queues.closed {
                return Err(NetworkClientError::Transport(
                    "connection closed".to_owned(),
                ));
            }
            // Eviction removes both the frame and its pending entry under the
            // queue lock. A producer that was waiting for space may not reinsert it.
            if let Some(id) = request_id
                && !self
                    .state
                    .lock()
                    .unwrap_or_else(|e| e.into_inner())
                    .pending
                    .contains_key(&id)
            {
                return Err(NetworkClientError::SessionUnavailable);
            }
            if let Some(deadline) = deadline
                && Instant::now() >= deadline
            {
                return Err(control_timeout_error());
            }
            let attempt = frame.take().expect("queued frame");
            match queues.try_enqueue(attempt) {
                Ok(()) => {
                    drop(queues);
                    self.wake();
                    return Ok(());
                }
                Err(returned) => {
                    frame = Some(returned);
                }
            }
            if let Some(deadline) = deadline {
                let Some(remaining) = deadline.checked_duration_since(Instant::now()) else {
                    return Err(control_timeout_error());
                };
                let (guard, _) = self
                    .queue_cv
                    .wait_timeout(queues, remaining)
                    .unwrap_or_else(|e| e.into_inner());
                queues = guard;
            } else {
                queues = self
                    .queue_cv
                    .wait(queues)
                    .unwrap_or_else(|e| e.into_inner());
            }
        }
    }

    pub(crate) fn request(&self, spec: RequestSpec<'_>) -> Result<Response, NetworkClientError> {
        if spec.cancel.is_some_and(|flag| flag.load(Ordering::Acquire)) {
            return Err(NetworkClientError::SessionUnavailable);
        }
        if !self.is_alive() {
            return Err(NetworkClientError::Transport(
                "connection closed".to_owned(),
            ));
        }
        let deadline = spec.timeout.map(|timeout| Instant::now() + timeout);
        let request_id = self.allocate_request_id();
        let payload = protocol::build_request(spec.op_code, spec.session_id, request_id, spec.body);
        let frame = encode_frame(&payload)?;
        let (completion, receiver) = mpsc::sync_channel(1);
        let pending = PendingRequest {
            op_code: spec.op_code,
            expected_session: spec.expected_session,
            kind: PendingKind::Normal,
            completion: Some(completion),
            observer: spec.observer,
            session_observer: spec.session_observer,
            owner_id: spec.owner_id,
            submitted_at: Instant::now(),
            metadata: spec.metadata,
        };
        let observer_for_enqueue = pending.observer.clone();
        self.state
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .pending
            .insert(request_id, pending);
        let queued = QueuedFrame {
            frame,
            priority: spec.priority,
            request_id: Some(request_id),
            owner_id: spec.owner_id,
            kind: if spec.metadata.is_some() {
                QueueKind::Data
            } else {
                QueueKind::Control
            },
            completion: None,
            enqueued_at: Instant::now(),
        };
        if let Err(error) = self.enqueue_with_wait(queued, deadline, spec.cancel) {
            self.state
                .lock()
                .unwrap_or_else(|e| e.into_inner())
                .pending
                .remove(&request_id);
            return Err(error);
        }
        if let Some(observer) = observer_for_enqueue {
            observer.request_enqueued();
        }
        let timeout_result = || {
            {
                let mut queues = self.queues.lock().unwrap_or_else(|e| e.into_inner());
                queues.remove_request(request_id);
            }
            self.queue_cv.notify_all();
            self.state
                .lock()
                .unwrap_or_else(|e| e.into_inner())
                .pending
                .remove(&request_id);
            control_timeout_error()
        };
        match deadline {
            Some(deadline) => {
                let Some(remaining) = deadline.checked_duration_since(Instant::now()) else {
                    return Err(timeout_result());
                };
                match receiver.recv_timeout(remaining) {
                    Ok(result) => result,
                    Err(mpsc::RecvTimeoutError::Timeout) => Err(timeout_result()),
                    Err(mpsc::RecvTimeoutError::Disconnected) => {
                        Err(NetworkClientError::Transport(
                            "connection closed while waiting for response".to_owned(),
                        ))
                    }
                }
            }
            None => match receiver.recv() {
                Ok(result) => result,
                Err(_) => Err(NetworkClientError::Transport(
                    "connection closed while waiting for response".to_owned(),
                )),
            },
        }
    }

    pub(crate) fn send_notice(
        &self,
        owner_id: u64,
        wire_session_id: u64,
        reason: SessionCloseReason,
        wait: Option<Duration>,
    ) -> Result<(), NetworkClientError> {
        if !self.is_alive() {
            return Err(NetworkClientError::Transport(
                "connection closed".to_owned(),
            ));
        }
        let body = protocol::build_session_close_notice_body(reason.code());
        let payload =
            protocol::build_notice(protocol::OP_SESSION_CLOSE_NOTICE, wire_session_id, &body);
        let frame = encode_frame(&payload)?;
        let deadline = wait.map(|timeout| Instant::now() + timeout);
        let (completion, receiver) = mpsc::sync_channel(1);
        let queued = QueuedFrame {
            frame,
            priority: Priority::Urgent,
            request_id: None,
            owner_id,
            kind: QueueKind::CloseNotice,
            completion: Some(completion),
            enqueued_at: Instant::now(),
        };
        self.enqueue_with_wait(queued, deadline, None)?;
        if let Some(deadline) = deadline {
            let Some(remaining) = deadline.checked_duration_since(Instant::now()) else {
                return Err(NetworkClientError::Transport(
                    "close notice was not fully written before deadline".to_owned(),
                ));
            };
            match receiver.recv_timeout(remaining) {
                Ok(()) => Ok(()),
                Err(_) => Err(NetworkClientError::Transport(
                    "close notice was not fully written before deadline".to_owned(),
                )),
            }
        } else {
            Ok(())
        }
    }

    pub(super) fn allocate_request_id(&self) -> u64 {
        let mut current = self.next_request_id.fetch_add(1, Ordering::AcqRel);
        if current == 0 {
            current = self.next_request_id.fetch_add(1, Ordering::AcqRel);
        }
        current
    }

    pub(super) fn enqueue_heartbeat(&self, request_id: u64, payload: Vec<u8>) {
        let frame = match encode_frame(&payload) {
            Ok(frame) => frame,
            Err(_) => return,
        };
        let now = Instant::now();
        {
            let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
            if state.heartbeat_request_id != 0 {
                return;
            }
            state.heartbeat_request_id = request_id;
            state.heartbeat_sent_at = Some(now);
            state.heartbeat_deadline = Some(now + self.config.heartbeat_timeout);
            state.pending.insert(
                request_id,
                PendingRequest {
                    op_code: protocol::OP_CONN_HEARTBEAT,
                    expected_session: ExpectedSession::Fixed(0),
                    kind: PendingKind::Heartbeat,
                    completion: None,
                    observer: None,
                    session_observer: None,
                    owner_id: 0,
                    submitted_at: now,
                    metadata: None,
                },
            );
        }
        let queued = QueuedFrame {
            frame,
            priority: Priority::Heartbeat,
            request_id: Some(request_id),
            owner_id: 0,
            kind: QueueKind::Control,
            completion: None,
            enqueued_at: now,
        };
        if self.enqueue_now(queued).is_err() {
            let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
            state.pending.remove(&request_id);
            state.heartbeat_request_id = 0;
            state.heartbeat_sent_at = None;
            state.heartbeat_deadline = None;
        }
    }
}
