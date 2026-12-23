use super::MockSession;
use super::{Ordering, Peer, ProtocolHeader, protocol};
use ring::{digest, hmac};
impl Peer {
    pub(super) fn auth_start(&mut self, header: ProtocolHeader, body: &[u8]) {
        let shared = &*self.shared;
        shared.auth_start_received.fetch_add(1, Ordering::AcqRel);
        if let Some(status) = *shared
            .auth_start_status
            .lock()
            .unwrap_or_else(|e| e.into_inner())
        {
            self.reply(header, status, &[]);
            return;
        }
        let disk_id_text = String::from_utf8_lossy(body).to_string();
        let accepted = body.len() == 16
            && shared
                .mock_disks
                .lock()
                .unwrap_or_else(|e| e.into_inner())
                .contains_key(&disk_id_text);
        if !accepted {
            self.reply(header, protocol::STATUS_AUTH_FAILED, &[]);
            return;
        }
        if shared
            .hold_auth_start_disks
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .contains(&disk_id_text)
        {
            shared.auth_held_count.fetch_add(1, Ordering::AcqRel);
            return;
        }
        let salt = [0x5Au8; 16];
        let token = vec![0x33u8; 49];
        self.challenge = Some((salt, token.clone(), disk_id_text));
        let mut response_body = Vec::with_capacity(21 + token.len());
        response_body.push(1);
        response_body.extend_from_slice(&60u16.to_be_bytes());
        response_body.extend_from_slice(&salt);
        response_body.extend_from_slice(&(token.len() as u16).to_be_bytes());
        response_body.extend_from_slice(&token);
        self.reply(header, protocol::STATUS_OK, &response_body);
    }

    pub(super) fn auth_finish(&mut self, header: ProtocolHeader, body: &[u8]) {
        let shared = &*self.shared;
        if shared.hold_auth_finish.load(Ordering::Acquire) {
            return;
        }
        if let Some(status) = *shared
            .auth_finish_status
            .lock()
            .unwrap_or_else(|e| e.into_inner())
        {
            self.reply(header, status, &[]);
            return;
        }
        let valid = (|| {
            if body.len() < 66 {
                return false;
            }
            let token_len = u16::from_be_bytes([body[0], body[1]]) as usize;
            if token_len == 0 || body.len() != 2 + token_len + 64 {
                return false;
            }
            let token = &body[2..2 + token_len];
            let proof = &body[2 + token_len..];
            let Some((salt, expected_token, disk_id)) = self.challenge.as_ref() else {
                return false;
            };
            if token != expected_token.as_slice() {
                return false;
            }
            let Some(claim_code) = shared
                .mock_disks
                .lock()
                .unwrap_or_else(|e| e.into_inner())
                .get(disk_id)
                .cloned()
            else {
                return false;
            };
            let digest = digest::digest(&digest::SHA512, claim_code.as_bytes());
            let key = hmac::Key::new(hmac::HMAC_SHA512, digest.as_ref());
            hmac::verify(&key, salt, proof).is_ok()
        })();
        if !valid {
            self.reply(header, protocol::STATUS_AUTH_FAILED, &[]);
            return;
        }
        let disk_id = self
            .challenge
            .take()
            .map(|(_, _, disk_id)| disk_id)
            .unwrap_or_default();
        let auth_id = shared.next_auth_id.fetch_add(1, Ordering::AcqRel);
        self.grants.insert(auth_id, disk_id);
        self.reply(header, protocol::STATUS_OK, &auth_id.to_be_bytes());
    }

    pub(super) fn session_open(&mut self, header: ProtocolHeader, body: &[u8]) {
        let shared = &*self.shared;
        if shared.hold_open.load(Ordering::Acquire) {
            return;
        }
        if let Some(status) = *shared.open_status.lock().unwrap_or_else(|e| e.into_inner()) {
            self.reply(header, status, &[]);
            return;
        }
        if body.len() != 8 {
            self.reply(header, protocol::STATUS_BAD_BODY, &[]);
            return;
        }
        let auth_id = u64::from_be_bytes(body.try_into().expect("auth id"));
        let Some(disk_id) = self.grants.remove(&auth_id) else {
            self.reply(header, protocol::STATUS_AUTH_ID_INVALID, &[]);
            return;
        };
        let reject_next = shared.reject_next_opens.load(Ordering::Acquire) > 0
            && shared
                .reject_next_opens
                .try_update(Ordering::AcqRel, Ordering::Acquire, |value| {
                    value.checked_sub(1)
                })
                .is_ok();
        let reject_disk = shared
            .reject_open_disks
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .contains(&disk_id);
        if reject_next || reject_disk {
            shared.open_rejected_count.fetch_add(1, Ordering::AcqRel);
            self.reply(header, protocol::STATUS_SESSION_OPEN_REJECTED, &[]);
            return;
        }
        let wire_id = shared.next_wire_session_id.fetch_add(1, Ordering::AcqRel);
        shared
            .last_wire_session_id
            .store(wire_id, Ordering::Release);
        shared.open_count.fetch_add(1, Ordering::AcqRel);
        self.wire_sessions
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .insert(wire_id);
        self.sessions.insert(wire_id, MockSession::default());
        let response_body = shared
            .open_success_body_override
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .clone()
            .unwrap_or_default();
        self.reply_with_notices(
            header,
            wire_id,
            &response_body,
            &shared.data_changed_with_open,
            &shared.route_lost_with_open,
        );
    }
}
