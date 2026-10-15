//! Receive loop, heartbeat loop and response dispatch.

use super::support::decrement_saturating;
use super::support::is_notice_payload;
use super::support::map_transport_error;
use super::*;

impl GatewayConnection {
    pub(super) fn handle_disconnect(&self, error: NetworkClientError) {
        if self
            .disconnect_started
            .compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire)
            .is_err()
        {
            return;
        }
        let diagnostic = NetworkDisconnectDiagnostic {
            reason_kind: error_kind(&error),
            connection: self.try_diagnostic_snapshot(),
        };
        let observer = self
            .disconnect_observer
            .lock()
            .expect("disconnect_observer poisoned")
            .clone();
        if let Some(observer) = observer {
            let _ = catch_unwind(AssertUnwindSafe(|| observer(diagnostic)));
        }
        let _ = self.transport.close();
        self.fail_all_pending(error.clone());
        self.reset_lifecycle();
        let disconnect_error_handlers = self
            .disconnect_error_handlers
            .lock()
            .expect("disconnect_error_handlers poisoned")
            .clone();
        for handler in disconnect_error_handlers {
            let error = error.clone();
            let _ = catch_unwind(AssertUnwindSafe(|| handler(error)));
        }
        let disconnect_handler = self
            .disconnect_handler
            .lock()
            .expect("disconnect_handler poisoned")
            .clone();
        if let Some(handler) = disconnect_handler {
            handler();
        }
        let disconnect_handlers = self
            .disconnect_handlers
            .lock()
            .expect("disconnect_handlers poisoned")
            .clone();
        for handler in disconnect_handlers {
            handler();
        }
    }

    pub(super) fn start_receive_loop(self: &Arc<Self>) {
        if self
            .receive_loop_started
            .compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire)
            .is_err()
        {
            return;
        }

        let connection = Arc::clone(self);
        let (notice_tx, notice_rx) = mpsc::sync_channel(NOTICE_QUEUE_CAPACITY);
        let notice_connection = Arc::clone(self);
        thread::spawn(move || {
            while let Ok(payload) = notice_rx.recv() {
                decrement_saturating(&notice_connection.notice_queue_depth);
                if !notice_connection.is_connected() {
                    return;
                }
                let _in_flight = InFlightGuard::enter(&notice_connection.notice_handler_in_flight);
                let dispatch = catch_unwind(AssertUnwindSafe(|| {
                    notice_connection.dispatch_response(payload)
                }));
                match dispatch {
                    Ok(Ok(())) => {}
                    Ok(Err(error)) => {
                        notice_connection.handle_disconnect(error);
                        return;
                    }
                    Err(_) => {
                        notice_connection.handle_disconnect(NetworkClientError::SessionUnavailable);
                        return;
                    }
                }
            }
        });

        thread::spawn(move || {
            loop {
                match connection.transport.recv_payload() {
                    Ok(payload) => {
                        if is_notice_payload(&payload) {
                            connection.notice_queue_depth.fetch_add(1, Ordering::AcqRel);
                            if notice_tx.try_send(payload).is_err() {
                                decrement_saturating(&connection.notice_queue_depth);
                                connection
                                    .handle_disconnect(NetworkClientError::SessionUnavailable);
                                return;
                            }
                        } else {
                            let _in_flight =
                                InFlightGuard::enter(&connection.response_handler_in_flight);
                            if let Err(error) = connection.dispatch_response(payload) {
                                connection.handle_disconnect(error);
                                return;
                            }
                        }
                    }
                    Err(error) => {
                        connection.handle_disconnect(map_transport_error(error));
                        return;
                    }
                }
            }
        });
    }

    pub(super) fn start_heartbeat_loop(self: &Arc<Self>) {
        if self
            .heartbeat_loop_started
            .compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire)
            .is_err()
        {
            return;
        }

        let connection = Arc::clone(self);
        thread::spawn(move || {
            loop {
                thread::sleep(CONN_HEARTBEAT_INTERVAL);
                if !connection.is_connected() {
                    return;
                }

                let request_id = connection.allocate_request_id();
                let payload = match ConnHeartbeatRequest.encode_request(request_id) {
                    Ok(payload) => payload,
                    Err(error) => {
                        connection.handle_disconnect(NetworkClientError::Protocol(error));
                        return;
                    }
                };
                let future = match connection.send_urgent_control_request(payload) {
                    Ok(future) => future,
                    Err(error) => {
                        connection.handle_disconnect(error);
                        return;
                    }
                };
                let sent_micros = monotonic_micros();
                connection
                    .heartbeat_request_id
                    .store(request_id, Ordering::Release);
                connection
                    .heartbeat_sent_micros
                    .store(sent_micros, Ordering::Release);
                connection.heartbeat_deadline_micros.store(
                    sent_micros.saturating_add(
                        u64::try_from(CONN_HEARTBEAT_TIMEOUT.as_micros()).unwrap_or(u64::MAX),
                    ),
                    Ordering::Release,
                );
                let response = match future.recv_timeout(CONN_HEARTBEAT_TIMEOUT) {
                    Ok(response) => response,
                    Err(error) => {
                        connection.handle_disconnect(error);
                        return;
                    }
                };
                if let Err(error) = ConnHeartbeatResponse::decode_response(&response, request_id) {
                    connection.handle_disconnect(NetworkClientError::Protocol(error));
                    return;
                }
                connection
                    .last_heartbeat_response_micros
                    .store(monotonic_micros(), Ordering::Release);
                connection.heartbeat_request_id.store(0, Ordering::Release);
                connection.heartbeat_sent_micros.store(0, Ordering::Release);
                connection
                    .heartbeat_deadline_micros
                    .store(0, Ordering::Release);
            }
        });
    }

    pub(super) fn dispatch_response(&self, payload: Vec<u8>) -> Result<(), NetworkClientError> {
        let header = parse_header(&payload).map_err(NetworkClientError::Protocol)?;
        if header.op_code == ClientOperationCode::SessionCloseNotice {
            let notice = SessionCloseNotice::decode_notice(&payload)
                .map_err(NetworkClientError::Protocol)?;
            self.clear_session(notice.session_id);
            let handler = self
                .session_notice_handler
                .lock()
                .expect("session_notice_handler poisoned")
                .clone();
            if let Some(handler) = handler {
                handler(notice);
            }
            return Ok(());
        }
        if header.op_code == ClientOperationCode::SessionDataChangedNotice {
            let notice = SessionDataChangedNotice::decode_notice(&payload)
                .map_err(NetworkClientError::Protocol)?;
            if !self.is_session_active(notice.session_id) {
                return Ok(());
            }
            let handler = self
                .session_data_changed_handler
                .lock()
                .expect("session_data_changed_handler poisoned")
                .clone();
            if let Some(handler) = handler {
                handler(notice);
            }
            return Ok(());
        }
        if !header.is_response() {
            return Err(NetworkClientError::Protocol(
                crate::protocol_client::ProtocolClientError::UnexpectedFlags {
                    expected: crate::protocol_client::FLAG_RESPONSE,
                    actual: header.flags,
                },
            ));
        }

        let pending = self.take_pending_request(header.request_id).ok_or(
            NetworkClientError::UnknownPendingRequest {
                request_id: header.request_id,
            },
        )?;

        if header.op_code != pending.op_code {
            let error = NetworkClientError::Protocol(
                crate::protocol_client::ProtocolClientError::UnexpectedOpCode {
                    expected: Some(pending.op_code),
                    actual: header.op_code as u8,
                },
            );
            let _ = pending.response_tx.send(Err(error));
            return Ok(());
        }

        let _ = pending.response_tx.send(Ok(payload));
        Ok(())
    }

    pub(super) fn take_pending_request(&self, request_id: u64) -> Option<PendingRequest> {
        self.pending_requests
            .lock()
            .expect("pending_requests poisoned")
            .remove(&request_id)
    }

    pub(super) fn fail_all_pending(&self, error: NetworkClientError) {
        let pending = {
            let mut pending = self
                .pending_requests
                .lock()
                .expect("pending_requests poisoned");
            pending.drain().map(|(_, value)| value).collect::<Vec<_>>()
        };

        for request in pending {
            let _ = request.response_tx.send(Err(error.clone()));
        }
    }
}
