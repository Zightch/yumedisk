//! Dispatch responses and notices in receive order, outside the connection lock.
use super::{Connection, ExpectedSession, PendingKind, Response};
use crate::{NetworkDisconnectReason, SessionCloseReason, protocol};
use std::sync::{
    Arc,
    atomic::Ordering,
    mpsc::{self, Receiver},
};
use std::time::{Duration, Instant};

pub(super) fn dispatch_loop(connection: Arc<Connection>, receiver: Receiver<Vec<u8>>) {
    loop {
        if !connection.is_alive() {
            break;
        }
        match receiver.recv_timeout(Duration::from_millis(10)) {
            Ok(frame) => {
                connection.inbound_pending.fetch_sub(1, Ordering::AcqRel);
                if !connection.is_alive() {
                    break;
                }
                if let Err((reason, detail)) = dispatch_frame(&connection, &frame) {
                    connection.fail(reason, &detail);
                    break;
                }
            }
            Err(mpsc::RecvTimeoutError::Timeout) => continue,
            Err(mpsc::RecvTimeoutError::Disconnected) => break,
        }
    }
    connection.closed.store(true, Ordering::Release);
}

fn dispatch_frame(
    connection: &Arc<Connection>,
    payload: &[u8],
) -> Result<(), (NetworkDisconnectReason, String)> {
    let (header, kind, body) = protocol::parse_message(payload)
        .map_err(|error| (NetworkDisconnectReason::Protocol, error.to_string()))?;
    match kind {
        protocol::HeaderKind::Response => {
            let mut state = connection.state.lock().unwrap_or_else(|e| e.into_inner());
            // Leave mismatches registered: connection failure must deliver
            // the protocol error to this caller as well as to its peers.
            let Some(pending) = state.pending.get(&header.request_id) else {
                return Ok(());
            };
            if pending.op_code != header.op_code {
                return Err((
                    NetworkDisconnectReason::Protocol,
                    "response opcode mismatch".to_owned(),
                ));
            }
            let session_ok = match pending.expected_session {
                ExpectedSession::Fixed(expected) => header.session_id == expected,
                ExpectedSession::OpenNew => true,
            };
            if !session_ok {
                return Err((
                    NetworkDisconnectReason::Protocol,
                    "response session id mismatch".to_owned(),
                ));
            }
            let pending = state
                .pending
                .remove(&header.request_id)
                .expect("matched request");
            if pending.kind == PendingKind::Heartbeat {
                if header.status_code != protocol::STATUS_OK {
                    return Err((
                        NetworkDisconnectReason::Protocol,
                        "heartbeat response status must be ok".to_owned(),
                    ));
                }
                if !body.is_empty() {
                    return Err((
                        NetworkDisconnectReason::Protocol,
                        "heartbeat response body must be empty".to_owned(),
                    ));
                }
                let now = Instant::now();
                state.heartbeat_request_id = 0;
                state.heartbeat_sent_at = None;
                state.heartbeat_deadline = None;
                state.last_heartbeat_response_at = Some(now);
                return Ok(());
            }
            if header.status_code == protocol::STATUS_OK
                && header.session_id != 0
                && let Some(observer) = pending.session_observer
            {
                // Register the observer while handling the open response
                // itself so notices in the same inbound batch can never fall
                // into a binding/observer registration window.
                state
                    .wire_sessions
                    .insert(header.session_id, (pending.owner_id, observer));
            }
            drop(state);
            connection
                .response_handler_in_flight
                .store(true, Ordering::Release);
            let response = Response {
                header,
                body: body.to_vec(),
            };
            // Observe wire order before waking the caller or dispatching the next frame.
            // A rejected pause acknowledgement fails this request, not the connection.
            let result = match pending.observer {
                Some(observer) => observer.response_received().map(|()| response),
                None => Ok(response),
            };
            // Reset the in-flight marker before handing the result to the
            // waiting request thread, so a snapshot taken immediately after
            // the call returns cannot observe a stale `true`.
            connection
                .response_handler_in_flight
                .store(false, Ordering::Release);
            if let Some(completion) = pending.completion {
                let _ = completion.send(result);
            }
            Ok(())
        }
        protocol::HeaderKind::Notice => {
            let notice = match header.op_code {
                protocol::OP_SESSION_DATA_CHANGED_NOTICE => {
                    if !body.is_empty() {
                        return Err((
                            NetworkDisconnectReason::Protocol,
                            "data changed notice body must be empty".to_owned(),
                        ));
                    }
                    Notice::DataChanged
                }
                protocol::OP_SESSION_CLOSE_NOTICE => {
                    let reason = protocol::parse_session_close_notice_body(body)
                        .map_err(|error| (NetworkDisconnectReason::Protocol, error.to_string()))?;
                    Notice::Close(SessionCloseReason::from_code(reason))
                }
                _ => {
                    return Err((
                        NetworkDisconnectReason::Protocol,
                        "unknown notice opcode".to_owned(),
                    ));
                }
            };
            let observer = {
                let state = connection.state.lock().unwrap_or_else(|e| e.into_inner());
                state
                    .wire_sessions
                    .get(&header.session_id)
                    .and_then(|(id, observer)| Some((*id, observer.upgrade()?)))
            };
            let Some((owner_id, observer)) = observer else {
                return Ok(());
            };
            connection
                .notice_handler_in_flight
                .store(true, Ordering::Release);
            match notice {
                Notice::DataChanged => {
                    observer.on_data_changed_notice(connection.generation, owner_id)
                }
                Notice::Close(reason) => {
                    observer.on_close_notice(connection.generation, owner_id, reason)
                }
            }
            connection
                .notice_handler_in_flight
                .store(false, Ordering::Release);
            Ok(())
        }
        protocol::HeaderKind::Request => Err((
            NetworkDisconnectReason::Protocol,
            "server sent a request frame".to_owned(),
        )),
    }
}

enum Notice {
    DataChanged,
    Close(SessionCloseReason),
}
