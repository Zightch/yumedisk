use super::super::wire::{parse_versions, read_response_body};
use super::write_payload;
use super::{Ordering, Peer, ProtocolHeader, protocol};
use std::{thread, time::Duration};
impl Peer {
    pub(super) fn compact_renegotiate(&mut self, header: ProtocolHeader, body: &[u8]) {
        let shared = &*self.shared;
        if shared.fatal_on_renegotiate.swap(false, Ordering::AcqRel) {
            let illegal = protocol::build_request(protocol::OP_CONN_HEARTBEAT, 0, 0xDEAD_BEEF, &[]);
            let _ = write_payload(&self.writer, &illegal);
            return;
        }
        if shared.hold_renegotiate.load(Ordering::Acquire) {
            return;
        }
        let Some(session) = self.sessions.get_mut(&header.session_id) else {
            self.reply(header, protocol::STATUS_SESSION_UNAVAILABLE, &[]);
            return;
        };
        if let Some(status) = *shared
            .renegotiate_status
            .lock()
            .unwrap_or_else(|e| e.into_inner())
        {
            self.reply(header, status, &[]);
            return;
        }
        if session.active {
            self.reply(header, protocol::STATUS_SESSION_ACTIVE, &[]);
            return;
        }
        let client_versions = match parse_versions(body) {
            Ok(versions) => versions,
            Err(()) => {
                self.reply(header, protocol::STATUS_BAD_BODY, &[]);
                return;
            }
        };
        let server_versions = shared
            .server_versions
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .clone();
        if !client_versions.contains(&0) || !server_versions.contains(&0) {
            self.reply(header, protocol::STATUS_COMPRESSION_VERSION_MISMATCH, &[]);
            return;
        }
        let selected = if let Some(overridden) = *shared
            .selected_version_override
            .lock()
            .unwrap_or_else(|e| e.into_inner())
        {
            overridden
        } else {
            client_versions
                .iter()
                .filter(|version| **version > 0 && server_versions.contains(version))
                .max()
                .copied()
                .unwrap_or(0)
        };
        let warning = if selected == 0
            && client_versions.iter().any(|version| *version > 0)
            && server_versions.iter().any(|version| *version > 0)
        {
            1
        } else {
            0
        };
        let mut response_body = Vec::with_capacity(4 + server_versions.len() * 2);
        response_body.extend_from_slice(&selected.to_be_bytes());
        response_body.push(server_versions.len() as u8);
        response_body.push(warning);
        for version in &server_versions {
            response_body.extend_from_slice(&version.to_be_bytes());
        }

        if let Some(override_body) = shared
            .renegotiate_body_override
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .clone()
        {
            self.reply(header, protocol::STATUS_OK, &override_body);
            return;
        }
        self.reply(header, protocol::STATUS_OK, &response_body);
    }

    pub(super) fn session_resume(&mut self, header: ProtocolHeader) {
        let shared = &*self.shared;
        if shared.hold_resume.load(Ordering::Acquire) {
            return;
        }
        let Some(session) = self.sessions.get_mut(&header.session_id) else {
            self.reply(header, protocol::STATUS_SESSION_UNAVAILABLE, &[]);
            return;
        };
        if let Some(status) = *shared
            .resume_status
            .lock()
            .unwrap_or_else(|e| e.into_inner())
        {
            self.reply(header, status, &[]);
            return;
        }
        if session.active {
            self.reject_transition(header.session_id);
            return;
        }
        session.active = true;
        let response_body = shared
            .resume_body_override
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .clone()
            .unwrap_or_default();
        self.reply_with_notices(
            header,
            header.session_id,
            &response_body,
            &shared.data_changed_with_resume,
            &shared.route_lost_with_resume,
        );
    }

    pub(super) fn session_pause(&mut self, header: ProtocolHeader) {
        let shared = &*self.shared;
        shared.pause_request_count.fetch_add(1, Ordering::AcqRel);
        let Some(session) = self.sessions.get_mut(&header.session_id) else {
            self.reply(header, protocol::STATUS_SESSION_UNAVAILABLE, &[]);
            return;
        };
        if !session.active {
            self.reject_transition(header.session_id);
            return;
        }
        session.active = false;
        while shared.hold_pause_response.load(Ordering::Acquire)
            && !shared.stop.load(Ordering::Acquire)
        {
            thread::sleep(Duration::from_millis(5));
        }
        let pause_body = shared
            .pause_body_override
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .clone()
            .unwrap_or_default();
        if shared.pause_ack_early.load(Ordering::Acquire) {
            session.held_reads.clear();
            self.reply(header, protocol::STATUS_OK, &pause_body);
            return;
        }
        let held = std::mem::take(&mut session.held_reads);
        for (read_header, offset, length) in held {
            let response_body = read_response_body(shared, offset, length);
            self.reply(read_header, protocol::STATUS_OK, &response_body);
        }
        self.reply(header, protocol::STATUS_OK, &pause_body);
    }

    pub(super) fn session_describe(&mut self, header: ProtocolHeader) {
        let shared = &*self.shared;
        shared.describe_count.fetch_add(1, Ordering::AcqRel);
        if shared.hold_describe.load(Ordering::Acquire) {
            return;
        }
        while shared.pause_describe_response.load(Ordering::Acquire)
            && !shared.stop.load(Ordering::Acquire)
        {
            thread::sleep(Duration::from_millis(5));
        }
        if !self.sessions.contains_key(&header.session_id) {
            self.reply(header, protocol::STATUS_SESSION_UNAVAILABLE, &[]);
            return;
        }
        if let Some(status) = *shared
            .describe_status
            .lock()
            .unwrap_or_else(|e| e.into_inner())
        {
            self.reply(header, status, &[]);
            return;
        }
        let metadata = *shared.metadata.lock().unwrap_or_else(|e| e.into_inner());
        let response_body = if let Some(override_body) = shared
            .describe_body_override
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .clone()
        {
            override_body
        } else {
            let mut response_body = Vec::with_capacity(28);
            response_body.extend_from_slice(&metadata.disk_size_bytes.to_be_bytes());
            let flags: u16 = if metadata.read_only { 1 } else { 0 };
            response_body.extend_from_slice(&flags.to_be_bytes());
            response_body.extend_from_slice(&0u16.to_be_bytes());
            response_body.extend_from_slice(&metadata.backend_id);
            response_body
        };
        self.reply(header, protocol::STATUS_OK, &response_body);
    }
}
