use super::super::wire::{decode_raw_or_solid, read_response_body};
use super::{Ordering, Peer, ProtocolHeader, protocol};
use std::net::Shutdown;
impl Peer {
    pub(super) fn read_at(&mut self, header: ProtocolHeader, body: &[u8]) {
        let shared = &*self.shared;
        shared.read_request_count.fetch_add(1, Ordering::AcqRel);
        if let Some(status) = *shared.read_status.lock().unwrap_or_else(|e| e.into_inner()) {
            self.reply(header, status, &[]);
            return;
        }
        let Some(session) = self.sessions.get_mut(&header.session_id) else {
            self.reply(header, protocol::STATUS_SESSION_UNAVAILABLE, &[]);
            return;
        };
        if !session.active {
            self.reply(header, protocol::STATUS_SESSION_PAUSED, &[]);
            return;
        }
        if body.len() != 12 {
            self.reply(header, protocol::STATUS_BAD_BODY, &[]);
            return;
        }
        let offset = u64::from_be_bytes(body[0..8].try_into().expect("offset"));
        let length = u32::from_be_bytes(body[8..12].try_into().expect("length")) as usize;
        if length == 0 || length > crate::MAX_DATA_PLANE_RAW_BYTES {
            self.reply(header, protocol::STATUS_IO_LARGE, &[]);
            return;
        }
        if shared.hold_reads.load(Ordering::Acquire) {
            session.held_reads.push((header, offset, length));
            return;
        }
        let response_body = shared
            .read_body_override
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .clone()
            .unwrap_or_else(|| read_response_body(shared, offset, length));
        self.reply(header, protocol::STATUS_OK, &response_body);
    }

    pub(super) fn write_at(&mut self, header: ProtocolHeader, body: &[u8]) {
        let shared = &*self.shared;
        shared.write_request_count.fetch_add(1, Ordering::AcqRel);
        let Some(session) = self.sessions.get_mut(&header.session_id) else {
            self.reply(header, protocol::STATUS_SESSION_UNAVAILABLE, &[]);
            return;
        };
        if !session.active {
            self.reply(header, protocol::STATUS_SESSION_PAUSED, &[]);
            return;
        }
        if body.len() < 13 {
            self.reply(header, protocol::STATUS_BAD_BODY, &[]);
            return;
        }
        let offset = u64::from_be_bytes(body[0..8].try_into().expect("offset"));
        let length = u32::from_be_bytes(body[8..12].try_into().expect("length")) as usize;
        let compress = body[12];
        let payload = &body[13..];
        let decoded = match decode_raw_or_solid(compress, payload, length) {
            Some(data) => data,
            None => {
                self.reply(header, protocol::STATUS_BAD_BODY, &[]);
                return;
            }
        };
        let metadata = *shared.metadata.lock().unwrap_or_else(|e| e.into_inner());
        if metadata.read_only {
            self.reply(header, protocol::STATUS_IO_READ_ONLY, &[]);
            return;
        }
        let mut data = shared.data.lock().unwrap_or_else(|e| e.into_inner());
        let Some(start) = usize::try_from(offset).ok() else {
            self.reply(header, protocol::STATUS_IO_OUT_OF_RANGE, &[]);
            return;
        };
        if start
            .checked_add(decoded.len())
            .is_none_or(|end| end > data.len())
        {
            self.reply(header, protocol::STATUS_IO_OUT_OF_RANGE, &[]);
            return;
        }
        data[start..start + decoded.len()].copy_from_slice(&decoded);
        shared.write_count.fetch_add(1, Ordering::AcqRel);
        drop(data);
        if shared.drop_after_write.swap(false, Ordering::AcqRel) {
            if let Ok(stream) = self.writer.lock() {
                let _ = stream.shutdown(Shutdown::Both);
            }
            return;
        }
        let response_body = shared
            .write_body_override
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .clone()
            .unwrap_or_default();
        self.reply(header, protocol::STATUS_OK, &response_body);
    }
}
