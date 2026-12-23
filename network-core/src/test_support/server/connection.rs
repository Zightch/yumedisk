//! Each accepted connection owns its challenges, grants and wire sessions.
mod control;
mod data;
mod open;

use super::{
    MockShared,
    wire::{perform_handshake, read_frame, write_all_locked, write_payload},
};
use crate::protocol::{self, ProtocolHeader};
use std::{
    collections::{HashMap, HashSet},
    net::TcpStream,
    sync::{
        Arc, Mutex,
        atomic::{AtomicBool, Ordering},
    },
};

#[derive(Default)]
struct MockSession {
    active: bool,
    held_reads: Vec<(ProtocolHeader, u64, usize)>,
}

struct Peer {
    writer: Arc<Mutex<TcpStream>>,
    wire_sessions: Arc<Mutex<HashSet<u64>>>,
    shared: Arc<MockShared>,
    challenge: Option<([u8; 16], Vec<u8>, String)>,
    grants: HashMap<u64, String>,
    sessions: HashMap<u64, MockSession>,
}

pub(super) fn connection_loop(
    mut stream: TcpStream,
    writer: Arc<Mutex<TcpStream>>,
    wire_sessions: Arc<Mutex<HashSet<u64>>>,
    shared: Arc<MockShared>,
) {
    if !perform_handshake(&mut stream, &writer, &shared) {
        return;
    }
    let mut peer = Peer {
        writer,
        wire_sessions,
        shared,
        challenge: None,
        grants: HashMap::new(),
        sessions: HashMap::new(),
    };
    loop {
        if peer.shared.stop.load(Ordering::Acquire) {
            break;
        }
        let Some(payload) = read_frame(&mut stream, &peer.shared.stop, &peer.shared.pause_reads)
        else {
            break;
        };
        let Ok(header) = protocol::parse_header(&payload) else {
            break;
        };
        let body = &payload[protocol::HEADER_SIZE..];
        match protocol::classify_header(header) {
            Ok(protocol::HeaderKind::Request) => {}
            Ok(protocol::HeaderKind::Notice) => {
                if header.op_code == protocol::OP_SESSION_CLOSE_NOTICE {
                    let reason = protocol::parse_session_close_notice_body(body).unwrap_or(0);
                    peer.shared
                        .close_notices
                        .lock()
                        .unwrap_or_else(|e| e.into_inner())
                        .push((header.session_id, reason));
                    peer.remove_session(header.session_id);
                }
                continue;
            }
            _ => continue,
        }
        match header.op_code {
            protocol::OP_AUTH_START => peer.auth_start(header, body),
            protocol::OP_AUTH_FINISH => peer.auth_finish(header, body),
            protocol::OP_SESSION_OPEN => peer.session_open(header, body),
            protocol::OP_COMPACT_RENEGOTIATE => peer.compact_renegotiate(header, body),
            protocol::OP_SESSION_RESUME => peer.session_resume(header),
            protocol::OP_SESSION_PAUSE => peer.session_pause(header),
            protocol::OP_SESSION_DESCRIBE => peer.session_describe(header),
            protocol::OP_READ_AT => peer.read_at(header, body),
            protocol::OP_WRITE_AT => peer.write_at(header, body),
            protocol::OP_CONN_HEARTBEAT => peer.conn_heartbeat(header),
            _ => peer.reply(header, protocol::STATUS_UNSUPPORTED_OP, &[]),
        }
    }
}

impl Peer {
    fn reply(&self, header: ProtocolHeader, status: u16, body: &[u8]) {
        let payload = protocol::build_response(
            header.op_code,
            header.request_id,
            header.session_id,
            status,
            body,
        );
        let _ = write_payload(&self.writer, &payload);
    }

    fn reply_with_notices(
        &self,
        header: ProtocolHeader,
        wire_id: u64,
        body: &[u8],
        changed: &AtomicBool,
        lost: &AtomicBool,
    ) {
        let response = protocol::build_response(
            header.op_code,
            header.request_id,
            wire_id,
            protocol::STATUS_OK,
            body,
        );
        let mut frames = crate::transport::encode_frame(&response).unwrap();
        if body.is_empty() {
            if changed.swap(false, Ordering::AcqRel) {
                let notice =
                    protocol::build_notice(protocol::OP_SESSION_DATA_CHANGED_NOTICE, wire_id, &[]);
                frames.extend(crate::transport::encode_frame(&notice).unwrap());
            }
            if lost.swap(false, Ordering::AcqRel) {
                let reason = protocol::build_session_close_notice_body(protocol::REASON_ROUTE_LOST);
                let notice =
                    protocol::build_notice(protocol::OP_SESSION_CLOSE_NOTICE, wire_id, &reason);
                frames.extend(crate::transport::encode_frame(&notice).unwrap());
            }
        }
        let _ = write_all_locked(&self.writer, &frames);
    }

    fn remove_session(&mut self, id: u64) {
        self.sessions.remove(&id);
        self.wire_sessions
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .remove(&id);
    }

    fn reject_transition(&mut self, id: u64) {
        let reason = protocol::build_session_close_notice_body(protocol::REASON_PROTOCOL_ERROR);
        let _ = write_payload(
            &self.writer,
            &protocol::build_notice(protocol::OP_SESSION_CLOSE_NOTICE, id, &reason),
        );
        self.remove_session(id);
    }
    fn conn_heartbeat(&mut self, header: ProtocolHeader) {
        let shared = &*self.shared;
        if shared.respond_heartbeat.load(Ordering::Acquire) {
            let status = shared
                .heartbeat_status
                .lock()
                .unwrap_or_else(|e| e.into_inner())
                .unwrap_or(protocol::STATUS_OK);
            let body = shared
                .heartbeat_body
                .lock()
                .unwrap_or_else(|e| e.into_inner())
                .clone()
                .unwrap_or_default();
            self.reply(header, status, &body);
        }
    }
}
