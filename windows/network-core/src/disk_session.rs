use std::sync::Arc;
use std::sync::Mutex;
use std::sync::TryLockError;
use std::sync::atomic::AtomicU8;
use std::sync::atomic::Ordering;

use super::error::NetworkClientError;
use super::gateway_connection::GatewayConnection;
use super::protocol_client::MAX_DATA_PLANE_RAW_BYTES;
use super::protocol_client::ProtocolClientError;
use super::protocol_client::ProtocolStatusCode;
use super::protocol_client::ReadAtRequest;
use super::protocol_client::ReadAtResponse;
use super::protocol_client::SESSION_CLOSE_REASON_NORMAL_CLOSE;
use super::protocol_client::SessionCloseNotice;
use super::protocol_client::WriteAtRequest;
use super::runtime_config::NetworkRuntimeConfig;
use super::runtime_config::NetworkRuntimeConfigHandle;
use crate::diagnostics::DiskSessionDiagnosticSnapshot;
use crate::diagnostics::error_kind;

const STATE_OPEN: u8 = 0;
const STATE_CLOSING: u8 = 1;
const STATE_CLOSED: u8 = 2;

#[derive(Debug, Clone)]
pub struct DiskSession {
    connection: Arc<GatewayConnection>,
    session_id: u64,
    lifecycle: Arc<DiskSessionLifecycle>,
    runtime_config: NetworkRuntimeConfigHandle,
}

#[derive(Debug)]
struct DiskSessionLifecycle {
    terminal_error: Mutex<Option<NetworkClientError>>,
    state: AtomicU8,
}

impl DiskSession {
    pub fn new(
        connection: Arc<GatewayConnection>,
        session_id: u64,
        runtime_config: NetworkRuntimeConfigHandle,
    ) -> Result<Self, NetworkClientError> {
        if session_id == 0 {
            return Err(NetworkClientError::InvalidArgument("session_id"));
        }
        if !connection.is_session_active(session_id) {
            return Err(NetworkClientError::InvalidState("session_id"));
        }

        Ok(Self {
            connection,
            session_id,
            lifecycle: Arc::new(DiskSessionLifecycle {
                terminal_error: Mutex::new(None),
                state: AtomicU8::new(STATE_OPEN),
            }),
            runtime_config,
        })
    }

    pub fn connection(&self) -> &Arc<GatewayConnection> {
        &self.connection
    }

    pub fn session_id(&self) -> u64 {
        self.session_id
    }

    pub fn runtime_config(&self) -> NetworkRuntimeConfig {
        self.runtime_config.snapshot()
    }

    pub fn set_runtime_config(&self, config: NetworkRuntimeConfig) {
        self.runtime_config.set(config);
    }

    pub fn is_closed(&self) -> bool {
        self.lifecycle.state.load(Ordering::Acquire) != STATE_OPEN
    }

    pub fn is_connection_alive(&self) -> bool {
        self.connection.is_connected()
    }

    pub fn is_terminal(&self) -> bool {
        self.lifecycle
            .terminal_error
            .lock()
            .expect("disk session terminal_error poisoned")
            .is_some()
    }

    pub fn try_diagnostic_snapshot(&self) -> DiskSessionDiagnosticSnapshot {
        let connection = self.connection.try_diagnostic_snapshot();
        let mut snapshot = DiskSessionDiagnosticSnapshot {
            session_id: self.session_id,
            lifecycle_state: self.lifecycle.state.load(Ordering::Acquire),
            connection_alive: connection.connected,
            ..DiskSessionDiagnosticSnapshot::default()
        };
        match self.lifecycle.terminal_error.try_lock() {
            Ok(error) => fill_terminal_snapshot(&mut snapshot, error.as_ref()),
            Err(TryLockError::WouldBlock) => {}
            Err(TryLockError::Poisoned(error)) => {
                fill_terminal_snapshot(&mut snapshot, error.into_inner().as_ref())
            }
        }
        if let Some(active) = self.connection.try_is_session_active(self.session_id) {
            snapshot.session_active_available = true;
            snapshot.session_active = active;
        }
        snapshot
    }

    pub(crate) fn mark_closed(&self) {
        self.lifecycle.state.store(STATE_CLOSED, Ordering::Release);
        self.connection.clear_session(self.session_id);
    }

    pub fn ensure_usable(&self) -> Result<(), NetworkClientError> {
        if let Some(error) = self
            .lifecycle
            .terminal_error
            .lock()
            .expect("disk session terminal_error poisoned")
            .clone()
        {
            return Err(error);
        }

        if self.is_closed() {
            return Err(NetworkClientError::SessionUnavailable);
        }

        if !self.is_connection_alive() || !self.connection.is_session_active(self.session_id) {
            self.mark_terminal(NetworkClientError::SessionUnavailable);
            return Err(NetworkClientError::SessionUnavailable);
        }
        Ok(())
    }

    pub fn close(&self) -> Result<(), NetworkClientError> {
        if self
            .lifecycle
            .state
            .compare_exchange(
                STATE_OPEN,
                STATE_CLOSING,
                Ordering::AcqRel,
                Ordering::Acquire,
            )
            .is_err()
        {
            return Ok(());
        }

        if self.can_send_close_notice() {
            let _ = self
                .connection
                .send_session_close_notice(SessionCloseNotice {
                    session_id: self.session_id,
                    reason_code: SESSION_CLOSE_REASON_NORMAL_CLOSE,
                });
        }

        self.mark_closed();
        Ok(())
    }

    pub fn read_at(&self, offset: u64, buffer: &mut [u8]) -> Result<(), NetworkClientError> {
        self.ensure_usable()?;
        if buffer.is_empty() {
            return Ok(());
        }

        let mut remaining = buffer;
        let mut chunk_offset = offset;
        while !remaining.is_empty() {
            let chunk_len = remaining.len().min(MAX_DATA_PLANE_RAW_BYTES as usize);
            let (chunk, rest) = remaining.split_at_mut(chunk_len);
            self.read_at_once(chunk_offset, chunk)?;
            chunk_offset = chunk_offset
                .checked_add(chunk_len as u64)
                .ok_or(NetworkClientError::InvalidArgument("offset"))?;
            remaining = rest;
        }
        Ok(())
    }

    fn read_at_once(&self, offset: u64, buffer: &mut [u8]) -> Result<(), NetworkClientError> {
        self.ensure_usable()?;
        if buffer.is_empty() {
            return Ok(());
        }

        let request_id = self.connection.allocate_request_id();
        let payload = ReadAtRequest {
            session_id: self.session_id,
            offset,
            length: u32::try_from(buffer.len())
                .map_err(|_| NetworkClientError::InvalidArgument("length"))?,
        }
        .encode_request(request_id)
        .map_err(NetworkClientError::Protocol)?;

        let response_payload = self.connection.send_request_and_wait(payload)?;
        let response = ReadAtResponse::decode_response(
            &response_payload,
            request_id,
            self.session_id,
            buffer.len() as u32,
        )
        .map_err(map_request_error(self))?;
        buffer.copy_from_slice(&response.data);
        Ok(())
    }

    pub fn write_at(&self, offset: u64, data: &[u8]) -> Result<(), NetworkClientError> {
        self.ensure_usable()?;
        if data.is_empty() {
            return Ok(());
        }

        let mut remaining = data;
        let mut chunk_offset = offset;
        while !remaining.is_empty() {
            let chunk_len = remaining.len().min(MAX_DATA_PLANE_RAW_BYTES as usize);
            let (chunk, rest) = remaining.split_at(chunk_len);
            self.write_at_once(chunk_offset, chunk)?;
            chunk_offset = chunk_offset
                .checked_add(chunk_len as u64)
                .ok_or(NetworkClientError::InvalidArgument("offset"))?;
            remaining = rest;
        }
        Ok(())
    }

    fn write_at_once(&self, offset: u64, data: &[u8]) -> Result<(), NetworkClientError> {
        self.ensure_usable()?;
        if data.is_empty() {
            return Ok(());
        }

        let request_id = self.connection.allocate_request_id();
        let payload = WriteAtRequest {
            session_id: self.session_id,
            offset,
            data: data.to_vec(),
        }
        .encode_request_with_config(request_id, self.runtime_config.snapshot())
        .map_err(NetworkClientError::Protocol)?;

        let response_payload = self.connection.send_request_and_wait(payload)?;
        WriteAtRequest::decode_response(&response_payload, request_id, self.session_id)
            .map_err(map_request_error(self))?;
        Ok(())
    }

    fn mark_terminal(&self, error: NetworkClientError) {
        self.lifecycle.state.store(STATE_CLOSED, Ordering::Release);
        let mut terminal_error = self
            .lifecycle
            .terminal_error
            .lock()
            .expect("disk session terminal_error poisoned");
        if terminal_error.is_none() {
            *terminal_error = Some(error);
        }
        self.connection.clear_session(self.session_id);
    }

    fn can_send_close_notice(&self) -> bool {
        self.lifecycle
            .terminal_error
            .lock()
            .expect("disk session terminal_error poisoned")
            .is_none()
            && self.is_connection_alive()
            && self.connection.is_session_active(self.session_id)
    }
}

fn fill_terminal_snapshot(
    snapshot: &mut DiskSessionDiagnosticSnapshot,
    error: Option<&NetworkClientError>,
) {
    snapshot.terminal_available = true;
    snapshot.terminal = error.is_some();
    snapshot.terminal_error_kind = error.map(error_kind).unwrap_or(0);
}

fn map_request_error<'a>(
    session: &'a DiskSession,
) -> impl FnOnce(ProtocolClientError) -> NetworkClientError + 'a {
    move |error| {
        let mapped = map_data_plane_error(error);
        if is_terminal_session_error(&mapped) {
            session.mark_terminal(mapped.clone());
        }
        mapped
    }
}

fn is_terminal_session_error(error: &NetworkClientError) -> bool {
    matches!(error, NetworkClientError::SessionUnavailable)
}

fn map_data_plane_error(error: ProtocolClientError) -> NetworkClientError {
    match error {
        ProtocolClientError::GatewayStatus(ProtocolStatusCode::ErrSessionUnavailable) => {
            NetworkClientError::SessionUnavailable
        }
        ProtocolClientError::GatewayStatus(ProtocolStatusCode::ErrIoOutOfRange) => {
            NetworkClientError::InvalidIo("out_of_range")
        }
        ProtocolClientError::GatewayStatus(ProtocolStatusCode::ErrIoTooLarge) => {
            NetworkClientError::InvalidIo("too_large")
        }
        ProtocolClientError::GatewayStatus(ProtocolStatusCode::ErrIoReadOnly) => {
            NetworkClientError::InvalidIo("read_only")
        }
        ProtocolClientError::GatewayStatus(ProtocolStatusCode::ErrIoFailed) => {
            NetworkClientError::IoFailed
        }
        other => NetworkClientError::Protocol(other),
    }
}

#[cfg(test)]
mod tests {
    use super::DiskSession;
    use super::map_data_plane_error;
    use crate::config::NetworkRuntimeConfig;
    use crate::config::NetworkRuntimeConfigHandle;
    use crate::network::ClientOperationCode;
    use crate::network::FLAG_RESPONSE;
    use crate::network::GatewayConnection;
    use crate::network::HEADER_SIZE;
    use crate::network::MAX_DATA_PLANE_RAW_BYTES;
    use crate::network::NetworkClientError;
    use crate::network::PROTOCOL_VERSION;
    use crate::network::ProtocolClientError;
    use crate::network::ProtocolHeader;
    use crate::network::ProtocolStatusCode;
    use crate::network::SESSION_CLOSE_REASON_NORMAL_CLOSE;
    use crate::network::expect_client_hello;
    use crate::network::transport_client::MAX_FRAME_PAYLOAD_BYTES;
    use crate::network::transport_client::read_frame_into;
    use crate::network::transport_client::write_frame;
    use std::net::TcpListener;
    use std::sync::Arc;
    use std::thread;

    fn incompressible_test_data(length: usize) -> Vec<u8> {
        let mut state = 0x9E3779B97F4A7C15u64;
        let mut output = Vec::with_capacity(length);
        for _ in 0..length {
            state ^= state << 7;
            state ^= state >> 9;
            state = state.wrapping_mul(0xA24BAED4963EE407);
            output.push((state & 0xFF) as u8);
        }
        output
    }

    fn staged_connection(server_url: &str, session_id: u64) -> Arc<GatewayConnection> {
        let connection = GatewayConnection::new_test_plaintext(server_url);
        connection
            .begin_session_open()
            .expect("begin session open should succeed");
        connection
            .finish_session_open(session_id)
            .expect("finish session open should succeed");
        connection
    }

    fn default_runtime_config_handle() -> NetworkRuntimeConfigHandle {
        NetworkRuntimeConfigHandle::default()
    }

    #[test]
    fn disk_session_tracks_session_handle_and_lifecycle() {
        let connection = staged_connection("zydn://127.0.0.1:1", 77);
        let session = DiskSession::new(connection, 77, default_runtime_config_handle())
            .expect("session should build");

        assert_eq!(session.session_id(), 77);
        assert!(!session.is_closed());
    }

    #[test]
    fn disk_session_diagnostic_snapshot_reports_terminal_state_and_contention() {
        let connection = staged_connection("zydn://127.0.0.1:1", 78);
        let session = DiskSession::new(connection, 78, default_runtime_config_handle())
            .expect("session should build");

        let initial = session.try_diagnostic_snapshot();
        assert!(initial.terminal_available);
        assert!(!initial.terminal);
        assert!(initial.session_active_available);
        assert!(initial.session_active);

        session.mark_terminal(NetworkClientError::SessionUnavailable);
        let terminal = session.try_diagnostic_snapshot();
        assert!(terminal.terminal_available);
        assert!(terminal.terminal);
        assert_eq!(terminal.terminal_error_kind, 7);

        let terminal_guard = session
            .lifecycle
            .terminal_error
            .lock()
            .expect("terminal error should not be poisoned");
        let contended = session.try_diagnostic_snapshot();
        assert!(!contended.terminal_available);
        drop(terminal_guard);
    }

    #[test]
    fn disk_session_shares_closed_state_across_clones() {
        let connection = staged_connection("zydn://127.0.0.1:1", 77);
        let session = DiskSession::new(connection, 77, default_runtime_config_handle())
            .expect("session should build");
        let cloned = session.clone();

        cloned.mark_closed();

        assert!(session.is_closed());
        assert_eq!(
            session
                .ensure_usable()
                .expect_err("closed session should fail")
                .to_string(),
            "session-unavailable"
        );
    }

    #[test]
    fn disk_session_rejects_invalid_inputs() {
        let connection = GatewayConnection::new_test_plaintext("zydn://127.0.0.1:1");

        let error = DiskSession::new(connection.clone(), 0, default_runtime_config_handle())
            .expect_err("zero session id should fail");
        assert_eq!(error.to_string(), "invalid-argument: session_id");

        let error = DiskSession::new(connection, 77, default_runtime_config_handle())
            .expect_err("inactive session should fail");
        assert_eq!(error.to_string(), "invalid-state: session_id");
    }

    #[test]
    fn disk_session_uses_read_and_write_data_plane_requests() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
        let address = listener.local_addr().expect("local addr should succeed");

        let server = thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("accept should succeed");
            expect_client_hello(&mut stream);
            let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];

            let read_request = read_frame_into(&mut stream, &mut buffer)
                .expect("read request should succeed")
                .to_vec();
            let read_header =
                crate::network::parse_request_header(&read_request).expect("parse read request");
            assert_eq!(read_header.op_code, ClientOperationCode::ReadAt);
            assert_eq!(
                &read_request[HEADER_SIZE..HEADER_SIZE + 8],
                &8u64.to_be_bytes()
            );
            assert_eq!(
                &read_request[HEADER_SIZE + 8..HEADER_SIZE + 12],
                &4u32.to_be_bytes()
            );

            let read_response = ProtocolHeader {
                protocol_version: PROTOCOL_VERSION,
                header_len: HEADER_SIZE as u8,
                op_code: ClientOperationCode::ReadAt,
                flags: FLAG_RESPONSE,
                status_code: ProtocolStatusCode::Ok,
                reserved: 0,
                request_id: read_header.request_id,
                session_id: read_header.session_id,
            }
            .encode(&[0, b'Y', b'U', b'M', b'E']);
            write_frame(&mut stream, &read_response).expect("write read response");

            let write_request = read_frame_into(&mut stream, &mut buffer)
                .expect("write request should succeed")
                .to_vec();
            let write_header =
                crate::network::parse_request_header(&write_request).expect("parse write request");
            assert_eq!(write_header.op_code, ClientOperationCode::WriteAt);
            assert_eq!(
                &write_request[HEADER_SIZE..HEADER_SIZE + 8],
                &12u64.to_be_bytes()
            );
            assert_eq!(
                &write_request[HEADER_SIZE + 8..HEADER_SIZE + 12],
                &4u32.to_be_bytes()
            );
            assert_eq!(write_request[HEADER_SIZE + 12], 0);
            assert_eq!(&write_request[HEADER_SIZE + 13..], b"DISK");

            let write_response = ProtocolHeader {
                protocol_version: PROTOCOL_VERSION,
                header_len: HEADER_SIZE as u8,
                op_code: ClientOperationCode::WriteAt,
                flags: FLAG_RESPONSE,
                status_code: ProtocolStatusCode::Ok,
                reserved: 0,
                request_id: write_header.request_id,
                session_id: write_header.session_id,
            }
            .encode(&[]);
            write_frame(&mut stream, &write_response).expect("write write response");
        });

        let connection = staged_connection(&format!("zydn://{address}"), 77);
        connection.connect().expect("connect should succeed");
        let session = DiskSession::new(connection.clone(), 77, default_runtime_config_handle())
            .expect("session should build");

        let mut read_buffer = [0u8; 4];
        session
            .read_at(8, &mut read_buffer)
            .expect("read should succeed");
        assert_eq!(&read_buffer, b"YUME");

        session.write_at(12, b"DISK").expect("write should succeed");

        connection.close().expect("close should succeed");
        server.join().expect("server should join");
    }

    #[test]
    fn disk_session_splits_large_read_requests_by_raw_limit() {
        let split_len = MAX_DATA_PLANE_RAW_BYTES as usize;
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
        let address = listener.local_addr().expect("local addr should succeed");

        let server = thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("accept should succeed");
            expect_client_hello(&mut stream);
            let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];

            let first = read_frame_into(&mut stream, &mut buffer)
                .expect("read first request should succeed")
                .to_vec();
            let first_header = crate::network::parse_request_header(&first).expect("parse first");
            assert_eq!(first_header.op_code, ClientOperationCode::ReadAt);
            assert_eq!(&first[HEADER_SIZE..HEADER_SIZE + 8], &0u64.to_be_bytes());
            assert_eq!(
                &first[HEADER_SIZE + 8..HEADER_SIZE + 12],
                &MAX_DATA_PLANE_RAW_BYTES.to_be_bytes()
            );

            let mut first_body = Vec::with_capacity(split_len + 1);
            first_body.push(0);
            first_body.extend(vec![b'A'; split_len]);
            let first_response = ProtocolHeader {
                protocol_version: PROTOCOL_VERSION,
                header_len: HEADER_SIZE as u8,
                op_code: ClientOperationCode::ReadAt,
                flags: FLAG_RESPONSE,
                status_code: ProtocolStatusCode::Ok,
                reserved: 0,
                request_id: first_header.request_id,
                session_id: first_header.session_id,
            }
            .encode(&first_body);
            write_frame(&mut stream, &first_response).expect("write first response");

            let second = read_frame_into(&mut stream, &mut buffer)
                .expect("read second request should succeed")
                .to_vec();
            let second_header =
                crate::network::parse_request_header(&second).expect("parse second");
            assert_eq!(second_header.op_code, ClientOperationCode::ReadAt);
            assert_eq!(
                &second[HEADER_SIZE..HEADER_SIZE + 8],
                &u64::from(MAX_DATA_PLANE_RAW_BYTES).to_be_bytes()
            );
            assert_eq!(
                &second[HEADER_SIZE + 8..HEADER_SIZE + 12],
                &4u32.to_be_bytes()
            );

            let second_response = ProtocolHeader {
                protocol_version: PROTOCOL_VERSION,
                header_len: HEADER_SIZE as u8,
                op_code: ClientOperationCode::ReadAt,
                flags: FLAG_RESPONSE,
                status_code: ProtocolStatusCode::Ok,
                reserved: 0,
                request_id: second_header.request_id,
                session_id: second_header.session_id,
            }
            .encode(&[0, b'B', b'B', b'B', b'B']);
            write_frame(&mut stream, &second_response).expect("write second response");
        });

        let connection = staged_connection(&format!("zydn://{address}"), 77);
        connection.connect().expect("connect should succeed");
        let session = DiskSession::new(connection.clone(), 77, default_runtime_config_handle())
            .expect("session should build");

        let mut read_buffer = vec![0u8; split_len + 4];
        session
            .read_at(0, &mut read_buffer)
            .expect("read should succeed");
        assert_eq!(&read_buffer[..split_len], vec![b'A'; split_len]);
        assert_eq!(&read_buffer[split_len..], b"BBBB");

        connection.close().expect("close should succeed");
        server.join().expect("server should join");
    }

    #[test]
    fn disk_session_splits_large_write_requests_by_raw_limit() {
        let split_len = MAX_DATA_PLANE_RAW_BYTES as usize;
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
        let address = listener.local_addr().expect("local addr should succeed");
        let write_data = incompressible_test_data(split_len + 4);
        let first_chunk = write_data[..split_len].to_vec();
        let second_chunk = write_data[split_len..].to_vec();

        let server = thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("accept should succeed");
            expect_client_hello(&mut stream);
            let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];

            let first = read_frame_into(&mut stream, &mut buffer)
                .expect("read first request should succeed")
                .to_vec();
            let first_header = crate::network::parse_request_header(&first).expect("parse first");
            assert_eq!(first_header.op_code, ClientOperationCode::WriteAt);
            assert_eq!(&first[HEADER_SIZE..HEADER_SIZE + 8], &8u64.to_be_bytes());
            assert_eq!(
                &first[HEADER_SIZE + 8..HEADER_SIZE + 12],
                &MAX_DATA_PLANE_RAW_BYTES.to_be_bytes()
            );
            assert_eq!(first[HEADER_SIZE + 12], 0);
            assert_eq!(&first[HEADER_SIZE + 13..], first_chunk.as_slice());

            let first_response = ProtocolHeader {
                protocol_version: PROTOCOL_VERSION,
                header_len: HEADER_SIZE as u8,
                op_code: ClientOperationCode::WriteAt,
                flags: FLAG_RESPONSE,
                status_code: ProtocolStatusCode::Ok,
                reserved: 0,
                request_id: first_header.request_id,
                session_id: first_header.session_id,
            }
            .encode(&[]);
            write_frame(&mut stream, &first_response).expect("write first response");

            let second = read_frame_into(&mut stream, &mut buffer)
                .expect("read second request should succeed")
                .to_vec();
            let second_header =
                crate::network::parse_request_header(&second).expect("parse second");
            assert_eq!(second_header.op_code, ClientOperationCode::WriteAt);
            assert_eq!(
                &second[HEADER_SIZE..HEADER_SIZE + 8],
                &(8u64 + u64::from(MAX_DATA_PLANE_RAW_BYTES)).to_be_bytes()
            );
            assert_eq!(
                &second[HEADER_SIZE + 8..HEADER_SIZE + 12],
                &4u32.to_be_bytes()
            );
            assert_eq!(second[HEADER_SIZE + 12], 0);
            assert_eq!(&second[HEADER_SIZE + 13..], second_chunk.as_slice());

            let second_response = ProtocolHeader {
                protocol_version: PROTOCOL_VERSION,
                header_len: HEADER_SIZE as u8,
                op_code: ClientOperationCode::WriteAt,
                flags: FLAG_RESPONSE,
                status_code: ProtocolStatusCode::Ok,
                reserved: 0,
                request_id: second_header.request_id,
                session_id: second_header.session_id,
            }
            .encode(&[]);
            write_frame(&mut stream, &second_response).expect("write second response");
        });

        let connection = staged_connection(&format!("zydn://{address}"), 77);
        connection.connect().expect("connect should succeed");
        let session = DiskSession::new(connection.clone(), 77, default_runtime_config_handle())
            .expect("session should build");

        session
            .write_at(8, &write_data)
            .expect("write should succeed");

        connection.close().expect("close should succeed");
        server.join().expect("server should join");
    }

    #[test]
    fn disk_session_write_honors_runtime_config_updates() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
        let address = listener.local_addr().expect("local addr should succeed");
        let data = b"ABCDEFGH".repeat(1024);
        let expected = data.clone();

        let server = thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("accept should succeed");
            expect_client_hello(&mut stream);
            let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];

            let write_request = read_frame_into(&mut stream, &mut buffer)
                .expect("write request should succeed")
                .to_vec();
            let write_header =
                crate::network::parse_request_header(&write_request).expect("parse write request");
            assert_eq!(write_header.op_code, ClientOperationCode::WriteAt);
            assert_eq!(write_request[HEADER_SIZE + 12], 0);
            assert_eq!(&write_request[HEADER_SIZE + 13..], expected.as_slice());

            let write_response = ProtocolHeader {
                protocol_version: PROTOCOL_VERSION,
                header_len: HEADER_SIZE as u8,
                op_code: ClientOperationCode::WriteAt,
                flags: FLAG_RESPONSE,
                status_code: ProtocolStatusCode::Ok,
                reserved: 0,
                request_id: write_header.request_id,
                session_id: write_header.session_id,
            }
            .encode(&[]);
            write_frame(&mut stream, &write_response).expect("write write response");
        });

        let connection = staged_connection(&format!("zydn://{address}"), 77);
        connection.connect().expect("connect should succeed");
        let runtime_config = NetworkRuntimeConfigHandle::default();
        let session = DiskSession::new(connection.clone(), 77, runtime_config.clone())
            .expect("session should build");

        runtime_config.set(NetworkRuntimeConfig {
            compression_enabled: false,
        });
        session.write_at(12, &data).expect("write should succeed");

        connection.close().expect("close should succeed");
        server.join().expect("server should join");
    }

    #[test]
    fn disk_session_returns_second_chunk_error_for_large_read() {
        let split_len = MAX_DATA_PLANE_RAW_BYTES as usize;
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
        let address = listener.local_addr().expect("local addr should succeed");

        let server = thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("accept should succeed");
            expect_client_hello(&mut stream);
            let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];

            let first = read_frame_into(&mut stream, &mut buffer)
                .expect("read first request should succeed")
                .to_vec();
            let first_header = crate::network::parse_request_header(&first).expect("parse first");
            assert_eq!(first_header.op_code, ClientOperationCode::ReadAt);

            let mut first_body = Vec::with_capacity(split_len + 1);
            first_body.push(0);
            first_body.extend(vec![b'A'; split_len]);
            let first_response = ProtocolHeader {
                protocol_version: PROTOCOL_VERSION,
                header_len: HEADER_SIZE as u8,
                op_code: ClientOperationCode::ReadAt,
                flags: FLAG_RESPONSE,
                status_code: ProtocolStatusCode::Ok,
                reserved: 0,
                request_id: first_header.request_id,
                session_id: first_header.session_id,
            }
            .encode(&first_body);
            write_frame(&mut stream, &first_response).expect("write first response");

            let second = read_frame_into(&mut stream, &mut buffer)
                .expect("read second request should succeed")
                .to_vec();
            let second_header =
                crate::network::parse_request_header(&second).expect("parse second");
            assert_eq!(second_header.op_code, ClientOperationCode::ReadAt);

            let second_response = ProtocolHeader {
                protocol_version: PROTOCOL_VERSION,
                header_len: HEADER_SIZE as u8,
                op_code: ClientOperationCode::ReadAt,
                flags: FLAG_RESPONSE,
                status_code: ProtocolStatusCode::ErrIoFailed,
                reserved: 0,
                request_id: second_header.request_id,
                session_id: second_header.session_id,
            }
            .encode(&[]);
            write_frame(&mut stream, &second_response).expect("write second response");
        });

        let connection = staged_connection(&format!("zydn://{address}"), 77);
        connection.connect().expect("connect should succeed");
        let session = DiskSession::new(connection.clone(), 77, default_runtime_config_handle())
            .expect("session should build");

        let mut read_buffer = vec![0u8; split_len + 4];
        let error = session
            .read_at(0, &mut read_buffer)
            .expect_err("second chunk failure should surface");
        assert_eq!(error, NetworkClientError::IoFailed);

        connection.close().expect("close should succeed");
        server.join().expect("server should join");
    }

    #[test]
    fn disk_session_close_sends_notice_and_marks_closed() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
        let address = listener.local_addr().expect("local addr should succeed");

        let server = thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("accept should succeed");
            expect_client_hello(&mut stream);
            let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];

            loop {
                let payload = read_frame_into(&mut stream, &mut buffer)
                    .expect("read frame should succeed")
                    .to_vec();
                let header = crate::network::parse_header(&payload).expect("parse frame header");
                match header.op_code {
                    ClientOperationCode::ConnHeartbeat => {
                        let response = ProtocolHeader {
                            protocol_version: PROTOCOL_VERSION,
                            header_len: HEADER_SIZE as u8,
                            op_code: ClientOperationCode::ConnHeartbeat,
                            flags: FLAG_RESPONSE,
                            status_code: ProtocolStatusCode::Ok,
                            reserved: 0,
                            request_id: header.request_id,
                            session_id: 0,
                        }
                        .encode(&[]);
                        write_frame(&mut stream, &response)
                            .expect("write heartbeat response should succeed");
                    }
                    ClientOperationCode::SessionCloseNotice => {
                        assert_eq!(header.flags, crate::network::FLAG_NOTICE);
                        assert_eq!(header.request_id, 0);
                        assert_eq!(header.session_id, 77);
                        assert_eq!(
                            &payload[HEADER_SIZE..],
                            &SESSION_CLOSE_REASON_NORMAL_CLOSE.to_be_bytes()
                        );
                        return;
                    }
                    other => panic!("unexpected op code: {other:?}"),
                }
            }
        });

        let connection = staged_connection(&format!("zydn://{address}"), 77);
        connection.connect().expect("connect should succeed");
        let session = DiskSession::new(connection.clone(), 77, default_runtime_config_handle())
            .expect("session should build");

        session.close().expect("close should succeed");
        assert!(session.is_closed());
        let mut read_buffer = [0u8; 1];
        assert_eq!(
            session
                .read_at(0, &mut read_buffer)
                .expect_err("closed session read should fail")
                .to_string(),
            "session-unavailable"
        );
        assert_eq!(
            session
                .write_at(0, b"x")
                .expect_err("closed session write should fail")
                .to_string(),
            "session-unavailable"
        );
        assert_eq!(connection.pending_request_count(), 0);

        server.join().expect("server should join");
        connection.close().expect("close should succeed");
    }

    #[test]
    fn disk_session_marks_itself_terminal_after_session_is_cleared() {
        let connection = staged_connection("zydn://127.0.0.1:1", 77);
        let session = DiskSession::new(connection.clone(), 77, default_runtime_config_handle())
            .expect("session should build");

        connection.clear_session(77);

        let error = session
            .ensure_usable()
            .expect_err("cleared session should fail");
        assert_eq!(error.to_string(), "session-unavailable");
        assert!(session.is_terminal());
        assert!(session.is_closed());
    }

    #[test]
    fn disk_session_maps_gateway_io_statuses_to_network_errors() {
        assert_eq!(
            map_data_plane_error(ProtocolClientError::GatewayStatus(
                ProtocolStatusCode::ErrIoOutOfRange
            )),
            NetworkClientError::InvalidIo("out_of_range")
        );
        assert_eq!(
            map_data_plane_error(ProtocolClientError::GatewayStatus(
                ProtocolStatusCode::ErrIoTooLarge
            )),
            NetworkClientError::InvalidIo("too_large")
        );
        assert_eq!(
            map_data_plane_error(ProtocolClientError::GatewayStatus(
                ProtocolStatusCode::ErrIoReadOnly
            )),
            NetworkClientError::InvalidIo("read_only")
        );
        assert_eq!(
            map_data_plane_error(ProtocolClientError::GatewayStatus(
                ProtocolStatusCode::ErrIoFailed
            )),
            NetworkClientError::IoFailed
        );
    }
}
