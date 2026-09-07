use std::fmt;
use std::sync::Arc;
use std::sync::Mutex;
use std::sync::TryLockError;
use std::sync::atomic::AtomicU8;
use std::sync::atomic::Ordering;
use std::time::Duration;

use super::connection_authenticator::AuthCredentials;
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
use super::reconnectable_session::GatewayRuntime;
use super::reconnectable_session::RECONNECT_STATE_CLOSING;
use super::reconnectable_session::RECONNECT_STATE_TERMINAL;
use super::reconnectable_session::ReconnectSession;
use super::reconnectable_session::SessionBinding;
use super::runtime_config::NetworkRuntimeConfig;
use super::runtime_config::NetworkRuntimeConfigHandle;
use super::session_describer::SessionMetadata;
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
    reconnect: Option<Arc<ReconnectSession>>,
}

struct DiskSessionLifecycle {
    terminal_error: Mutex<Option<NetworkClientError>>,
    state: AtomicU8,
    terminal_handler: Mutex<Option<Arc<dyn Fn(NetworkClientError) + Send + Sync>>>,
}

impl fmt::Debug for DiskSessionLifecycle {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        formatter
            .debug_struct("DiskSessionLifecycle")
            .field("state", &self.state.load(Ordering::Acquire))
            .field(
                "terminal_error",
                &self
                    .terminal_error
                    .lock()
                    .expect("disk session terminal_error poisoned")
                    .as_ref()
                    .map(error_kind),
            )
            .finish()
    }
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
                terminal_handler: Mutex::new(None),
            }),
            runtime_config,
            reconnect: None,
        })
    }

    pub fn new_with_auto_reconnect(
        connection: Arc<GatewayConnection>,
        session_id: u64,
        runtime_config: NetworkRuntimeConfigHandle,
        credentials: AuthCredentials,
        expected_metadata: SessionMetadata,
    ) -> Result<Self, NetworkClientError> {
        let runtime = GatewayRuntime::new(connection.clone());
        Self::new_with_auto_reconnect_in_runtime(
            connection,
            session_id,
            runtime_config,
            credentials,
            expected_metadata,
            runtime,
        )
    }

    pub fn new_with_auto_reconnect_in_runtime(
        connection: Arc<GatewayConnection>,
        session_id: u64,
        runtime_config: NetworkRuntimeConfigHandle,
        credentials: AuthCredentials,
        expected_metadata: SessionMetadata,
        runtime: GatewayRuntime,
    ) -> Result<Self, NetworkClientError> {
        Self::new_with_auto_reconnect_in_runtime_for_logical_id(
            session_id,
            connection,
            session_id,
            runtime_config,
            credentials,
            expected_metadata,
            runtime,
        )
    }

    pub(crate) fn new_with_auto_reconnect_in_runtime_for_logical_id(
        logical_session_id: u64,
        connection: Arc<GatewayConnection>,
        session_id: u64,
        runtime_config: NetworkRuntimeConfigHandle,
        credentials: AuthCredentials,
        expected_metadata: SessionMetadata,
        runtime: GatewayRuntime,
    ) -> Result<Self, NetworkClientError> {
        if session_id == 0 {
            return Err(NetworkClientError::InvalidArgument("session_id"));
        }
        if !connection.is_session_active(session_id) {
            return Err(NetworkClientError::InvalidState("session_id"));
        }
        if credentials.disk_id().is_empty() {
            return Err(NetworkClientError::InvalidArgument("disk_id"));
        }

        let reconnect = runtime.register_session_with_logical_id(
            logical_session_id,
            connection.clone(),
            session_id,
            credentials,
            expected_metadata,
        )?;

        Ok(Self {
            connection,
            session_id,
            lifecycle: Arc::new(DiskSessionLifecycle {
                terminal_error: Mutex::new(None),
                state: AtomicU8::new(STATE_OPEN),
                terminal_handler: Mutex::new(None),
            }),
            runtime_config,
            reconnect: Some(reconnect),
        })
    }

    pub fn connection(&self) -> &Arc<GatewayConnection> {
        &self.connection
    }

    pub fn active_connection(&self) -> Option<Arc<GatewayConnection>> {
        self.reconnect
            .as_ref()
            .and_then(|reconnect| reconnect.current_connection())
            .or_else(|| Some(Arc::clone(&self.connection)))
    }

    pub fn runtime(&self) -> Option<GatewayRuntime> {
        self.reconnect.as_ref().map(|reconnect| reconnect.runtime())
    }

    pub fn session_id(&self) -> u64 {
        self.reconnect
            .as_ref()
            .and_then(|reconnect| reconnect.session_id())
            .unwrap_or(self.session_id)
    }

    pub fn runtime_config(&self) -> NetworkRuntimeConfig {
        self.runtime_config.snapshot()
    }

    pub fn set_runtime_config(&self, config: NetworkRuntimeConfig) {
        self.runtime_config.set(config);
    }

    pub(crate) fn set_terminal_handler(
        &self,
        handler: Option<Arc<dyn Fn(NetworkClientError) + Send + Sync>>,
    ) {
        *self
            .lifecycle
            .terminal_handler
            .lock()
            .expect("disk session terminal handler poisoned") = handler;
    }

    pub fn is_closed(&self) -> bool {
        if let Some(reconnect) = &self.reconnect {
            return reconnect.is_closed();
        }
        self.lifecycle.state.load(Ordering::Acquire) != STATE_OPEN
    }

    pub fn is_connection_alive(&self) -> bool {
        self.reconnect
            .as_ref()
            .map(|reconnect| reconnect.is_connection_alive())
            .unwrap_or_else(|| self.connection.is_connected())
    }

    pub fn is_terminal(&self) -> bool {
        if let Some(reconnect) = &self.reconnect {
            return reconnect.is_terminal();
        }
        self.lifecycle
            .terminal_error
            .lock()
            .expect("disk session terminal_error poisoned")
            .is_some()
    }

    pub fn is_reconnecting(&self) -> bool {
        self.reconnect
            .as_ref()
            .is_some_and(|reconnect| reconnect.is_reconnecting())
    }

    pub fn request_reconnect(&self) {
        if let Some(reconnect) = &self.reconnect {
            reconnect.request_reconnect_now();
        }
    }

    pub(crate) fn request_session_restore(&self, generation: u64) -> bool {
        self.reconnect
            .as_ref()
            .is_some_and(|reconnect| reconnect.binding_lost(generation))
    }

    pub fn try_diagnostic_snapshot(&self) -> DiskSessionDiagnosticSnapshot {
        let (session_id, connection, reconnect_snapshot) = match &self.reconnect {
            Some(reconnect) => {
                let snapshot = reconnect.try_snapshot();
                let connection = snapshot
                    .connection
                    .as_ref()
                    .map(|binding| binding.connection.try_diagnostic_snapshot())
                    .unwrap_or_else(|| self.connection.try_diagnostic_snapshot());
                (snapshot.session_id, connection, Some(snapshot))
            }
            None => (
                self.session_id,
                self.connection.try_diagnostic_snapshot(),
                None,
            ),
        };
        let mut snapshot = DiskSessionDiagnosticSnapshot {
            session_id,
            lifecycle_state: self.lifecycle.state.load(Ordering::Acquire),
            connection_alive: connection.connected,
            ..DiskSessionDiagnosticSnapshot::default()
        };
        if let Some(reconnect) = reconnect_snapshot {
            snapshot.reconnect_enabled = true;
            snapshot.reconnect_state = reconnect.phase;
            snapshot.reconnect_generation = reconnect.generation;
            snapshot.reconnect_attempt_count = reconnect.attempt_count;
            snapshot.reconnect_blocked_io = reconnect.blocked_io;
            snapshot.lifecycle_state = if reconnect.phase == RECONNECT_STATE_CLOSING
                || reconnect.phase == RECONNECT_STATE_TERMINAL
            {
                STATE_CLOSED
            } else {
                STATE_OPEN
            };
            if reconnect.terminal_error.is_some() {
                snapshot.terminal_available = true;
                snapshot.terminal = true;
                snapshot.terminal_error_kind = reconnect
                    .terminal_error
                    .as_ref()
                    .map(error_kind)
                    .unwrap_or_default();
            }
            snapshot.session_active_available = reconnect.connection.is_some();
            snapshot.session_active = reconnect
                .connection
                .as_ref()
                .is_some_and(|binding| binding.connection.is_session_active(binding.session_id));
            return snapshot;
        }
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
        if let Some(reconnect) = &self.reconnect {
            reconnect.close();
            return;
        }
        self.lifecycle.state.store(STATE_CLOSED, Ordering::Release);
        self.connection.clear_session(self.session_id);
    }

    pub fn ensure_usable(&self) -> Result<(), NetworkClientError> {
        if let Some(reconnect) = &self.reconnect {
            reconnect.wait_for_binding().map(|_| ())
        } else {
            self.ensure_static_usable()
        }
    }

    pub fn ensure_currently_usable(&self, timeout: Duration) -> Result<(), NetworkClientError> {
        if let Some(reconnect) = &self.reconnect {
            reconnect.wait_for_current_binding(timeout).map(|_| ())
        } else {
            self.ensure_static_usable()
        }
    }

    pub fn try_ensure_usable(&self) -> Result<(), NetworkClientError> {
        if let Some(reconnect) = &self.reconnect {
            reconnect.try_current_binding().map(|_| ())
        } else {
            self.ensure_static_usable()
        }
    }

    fn ensure_static_usable(&self) -> Result<(), NetworkClientError> {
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
        if let Some(reconnect) = &self.reconnect {
            reconnect.close();
            return Ok(());
        }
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
                .send_session_close_notice_and_wait(SessionCloseNotice {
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
        if buffer.is_empty() {
            return Ok(());
        }

        loop {
            let binding = self.current_binding()?;
            let request_id = binding.connection.allocate_request_id();
            let payload = ReadAtRequest {
                session_id: binding.session_id,
                offset,
                length: u32::try_from(buffer.len())
                    .map_err(|_| NetworkClientError::InvalidArgument("length"))?,
            }
            .encode_request(request_id)
            .map_err(NetworkClientError::Protocol)?;

            let response_payload = match binding.connection.send_request_and_wait(payload) {
                Ok(response) => response,
                Err(error) if self.should_retry_after_disconnect(&binding, &error) => continue,
                Err(error) => return Err(error),
            };
            let response = match ReadAtResponse::decode_response(
                &response_payload,
                request_id,
                binding.session_id,
                buffer.len() as u32,
            )
            .map_err(map_request_error(self))
            {
                Ok(response) => response,
                Err(error) if self.should_retry_after_disconnect(&binding, &error) => continue,
                Err(error) => return Err(error),
            };
            buffer.copy_from_slice(&response.data);
            return Ok(());
        }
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
        if data.is_empty() {
            return Ok(());
        }

        loop {
            let binding = self.current_binding()?;
            let request_id = binding.connection.allocate_request_id();
            let payload = WriteAtRequest {
                session_id: binding.session_id,
                offset,
                data: data.to_vec(),
            }
            .encode_request_with_config(request_id, self.runtime_config.snapshot())
            .map_err(NetworkClientError::Protocol)?;

            let response_payload = match binding.connection.send_request_and_wait(payload) {
                Ok(response) => response,
                Err(error) if self.should_retry_after_disconnect(&binding, &error) => continue,
                Err(error) => return Err(error),
            };
            let response =
                WriteAtRequest::decode_response(&response_payload, request_id, binding.session_id)
                    .map_err(map_request_error(self));
            match response {
                Ok(()) => return Ok(()),
                Err(error) if self.should_retry_after_disconnect(&binding, &error) => continue,
                Err(error) => return Err(error),
            }
        }
    }

    fn current_binding(&self) -> Result<SessionBinding, NetworkClientError> {
        self.reconnect
            .as_ref()
            .map(|reconnect| reconnect.wait_for_binding())
            .unwrap_or_else(|| {
                self.ensure_static_usable()?;
                Ok(SessionBinding {
                    connection: Arc::clone(&self.connection),
                    session_id: self.session_id,
                    generation: 0,
                })
            })
    }

    fn should_retry_after_disconnect(
        &self,
        binding: &SessionBinding,
        error: &NetworkClientError,
    ) -> bool {
        if self.reconnect.is_none()
            || !matches!(
                error,
                NetworkClientError::SessionUnavailable | NetworkClientError::Transport(_)
            )
        {
            return false;
        }
        self.reconnect
            .as_ref()
            .expect("reconnect session should exist")
            .request_reconnect(binding.generation);
        true
    }

    pub(crate) fn mark_terminal(&self, error: NetworkClientError) {
        if let Some(reconnect) = &self.reconnect {
            reconnect.mark_terminal(error);
            return;
        }
        self.lifecycle.state.store(STATE_CLOSED, Ordering::Release);
        let should_notify = {
            let mut terminal_error = self
                .lifecycle
                .terminal_error
                .lock()
                .expect("disk session terminal_error poisoned");
            if terminal_error.is_none() {
                *terminal_error = Some(error.clone());
                true
            } else {
                false
            }
        };
        self.connection.clear_session(self.session_id);
        if should_notify {
            let handler = self
                .lifecycle
                .terminal_handler
                .lock()
                .expect("disk session terminal handler poisoned")
                .clone();
            if let Some(handler) = handler {
                handler(error);
            }
        }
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
    matches!(error, NetworkClientError::Protocol(_))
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
    use super::SessionMetadata;
    use super::is_terminal_session_error;
    use super::map_data_plane_error;
    use crate::client::GatewayRuntime;
    use crate::config::NetworkRuntimeConfig;
    use crate::config::NetworkRuntimeConfigHandle;
    use crate::connection_authenticator::AuthCredentials;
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
    use std::io::Read;
    use std::net::TcpListener;
    use std::sync::Arc;
    use std::thread;
    use std::time::Duration;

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

    fn read_next_request(
        stream: &mut std::net::TcpStream,
        buffer: &mut [u8],
        expected: ClientOperationCode,
    ) -> Vec<u8> {
        loop {
            let request = read_frame_into(stream, buffer)
                .expect("request should arrive")
                .to_vec();
            let header = crate::network::parse_request_header(&request).expect("parse request");
            if header.op_code == ClientOperationCode::ConnHeartbeat {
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
                write_frame(stream, &response).expect("write heartbeat response");
                continue;
            }
            assert_eq!(header.op_code, expected);
            return request;
        }
    }

    fn serve_reconnect_auth(stream: &mut std::net::TcpStream, buffer: &mut [u8], auth_id: u64) {
        let auth_start = read_next_request(stream, buffer, ClientOperationCode::AuthStart);
        let auth_start_header =
            crate::network::parse_request_header(&auth_start).expect("parse auth start");
        let mut auth_start_body = Vec::new();
        auth_start_body.push(1);
        auth_start_body.extend_from_slice(&30u16.to_be_bytes());
        auth_start_body.extend_from_slice(&[7u8; 16]);
        auth_start_body.extend_from_slice(&3u16.to_be_bytes());
        auth_start_body.extend_from_slice(b"tok");
        let auth_start_response = ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: HEADER_SIZE as u8,
            op_code: ClientOperationCode::AuthStart,
            flags: FLAG_RESPONSE,
            status_code: ProtocolStatusCode::Ok,
            reserved: 0,
            request_id: auth_start_header.request_id,
            session_id: 0,
        }
        .encode(&auth_start_body);
        write_frame(stream, &auth_start_response).expect("write auth start response");

        let auth_finish = read_next_request(stream, buffer, ClientOperationCode::AuthFinish);
        let auth_finish_header =
            crate::network::parse_request_header(&auth_finish).expect("parse auth finish");
        let auth_finish_response = ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: HEADER_SIZE as u8,
            op_code: ClientOperationCode::AuthFinish,
            flags: FLAG_RESPONSE,
            status_code: ProtocolStatusCode::Ok,
            reserved: 0,
            request_id: auth_finish_header.request_id,
            session_id: 0,
        }
        .encode(&auth_id.to_be_bytes());
        write_frame(stream, &auth_finish_response).expect("write auth finish response");
    }

    fn serve_reconnect_open(
        stream: &mut std::net::TcpStream,
        buffer: &mut [u8],
        auth_id: u64,
        session_id: u64,
    ) {
        serve_reconnect_open_with_metadata(stream, buffer, auth_id, session_id, 4096, false);
    }

    fn serve_reconnect_open_with_metadata(
        stream: &mut std::net::TcpStream,
        buffer: &mut [u8],
        auth_id: u64,
        session_id: u64,
        disk_size_bytes: u64,
        read_only: bool,
    ) {
        serve_reconnect_auth(stream, buffer, auth_id);

        let open = read_next_request(stream, buffer, ClientOperationCode::SessionOpen);
        let open_header = crate::network::parse_request_header(&open).expect("parse open");
        let open_response = ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: HEADER_SIZE as u8,
            op_code: ClientOperationCode::SessionOpen,
            flags: FLAG_RESPONSE,
            status_code: ProtocolStatusCode::Ok,
            reserved: 0,
            request_id: open_header.request_id,
            session_id,
        }
        .encode(&[]);
        write_frame(stream, &open_response).expect("write open response");

        let describe = read_next_request(stream, buffer, ClientOperationCode::SessionDescribe);
        let describe_header =
            crate::network::parse_request_header(&describe).expect("parse describe");
        assert_eq!(describe_header.session_id, session_id);
        let mut describe_body = Vec::new();
        describe_body.extend_from_slice(&disk_size_bytes.to_be_bytes());
        describe_body.extend_from_slice(&u16::from(read_only).to_be_bytes());
        describe_body.extend_from_slice(&0u16.to_be_bytes());
        describe_body.extend_from_slice(&[9u8; 16]);
        let describe_response = ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: HEADER_SIZE as u8,
            op_code: ClientOperationCode::SessionDescribe,
            flags: FLAG_RESPONSE,
            status_code: ProtocolStatusCode::Ok,
            reserved: 0,
            request_id: describe_header.request_id,
            session_id,
        }
        .encode(&describe_body);
        write_frame(stream, &describe_response).expect("write describe response");
    }

    fn serve_reconnect_open_rejected(stream: &mut std::net::TcpStream, buffer: &mut [u8]) {
        serve_reconnect_auth(stream, buffer, 2);
        let open = read_next_request(stream, buffer, ClientOperationCode::SessionOpen);
        let open_header = crate::network::parse_request_header(&open).expect("parse open");
        let open_response = ProtocolHeader {
            protocol_version: PROTOCOL_VERSION,
            header_len: HEADER_SIZE as u8,
            op_code: ClientOperationCode::SessionOpen,
            flags: FLAG_RESPONSE,
            status_code: ProtocolStatusCode::ErrSessionOpenRejected,
            reserved: 0,
            request_id: open_header.request_id,
            session_id: 0,
        }
        .encode(&[]);
        write_frame(stream, &open_response).expect("write open reject response");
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
    fn session_unavailable_data_error_remains_reconnectable() {
        let error = map_data_plane_error(ProtocolClientError::GatewayStatus(
            ProtocolStatusCode::ErrSessionUnavailable,
        ));
        assert_eq!(error, NetworkClientError::SessionUnavailable);
        assert!(!is_terminal_session_error(&error));
    }

    #[test]
    fn malformed_data_response_is_terminal() {
        let error = map_data_plane_error(ProtocolClientError::InvalidBody("read-response"));
        assert_eq!(
            error,
            NetworkClientError::Protocol(ProtocolClientError::InvalidBody("read-response"))
        );
        assert!(is_terminal_session_error(&error));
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

            let mut close_probe = [0u8; 1];
            let _ = stream.read(&mut close_probe);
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
    fn reconnecting_disk_session_reauthenticates_and_retries_pending_read() {
        let claim_code =
            "A1b2C3d4E5f6G7h8abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ab";
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
        let address = listener
            .local_addr()
            .expect("local address should be available");
        let server = thread::spawn(move || {
            let (mut first, _) = listener.accept().expect("initial connection should arrive");
            expect_client_hello(&mut first);
            thread::sleep(Duration::from_millis(25));
            drop(first);

            let (mut stream, _) = listener.accept().expect("reconnect should arrive");
            expect_client_hello(&mut stream);
            let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];

            let auth_start =
                read_next_request(&mut stream, &mut buffer, ClientOperationCode::AuthStart);
            let auth_start_header =
                crate::network::parse_request_header(&auth_start).expect("parse auth start");
            assert_eq!(auth_start_header.op_code, ClientOperationCode::AuthStart);
            let mut auth_start_body = Vec::new();
            auth_start_body.push(1);
            auth_start_body.extend_from_slice(&30u16.to_be_bytes());
            auth_start_body.extend_from_slice(&[7u8; 16]);
            auth_start_body.extend_from_slice(&3u16.to_be_bytes());
            auth_start_body.extend_from_slice(b"tok");
            let auth_start_response = ProtocolHeader {
                protocol_version: PROTOCOL_VERSION,
                header_len: HEADER_SIZE as u8,
                op_code: ClientOperationCode::AuthStart,
                flags: FLAG_RESPONSE,
                status_code: ProtocolStatusCode::Ok,
                reserved: 0,
                request_id: auth_start_header.request_id,
                session_id: 0,
            }
            .encode(&auth_start_body);
            write_frame(&mut stream, &auth_start_response).expect("write auth start response");

            let auth_finish =
                read_next_request(&mut stream, &mut buffer, ClientOperationCode::AuthFinish);
            let auth_finish_header =
                crate::network::parse_request_header(&auth_finish).expect("parse auth finish");
            assert_eq!(auth_finish_header.op_code, ClientOperationCode::AuthFinish);
            let auth_finish_response = ProtocolHeader {
                protocol_version: PROTOCOL_VERSION,
                header_len: HEADER_SIZE as u8,
                op_code: ClientOperationCode::AuthFinish,
                flags: FLAG_RESPONSE,
                status_code: ProtocolStatusCode::Ok,
                reserved: 0,
                request_id: auth_finish_header.request_id,
                session_id: 0,
            }
            .encode(&2u64.to_be_bytes());
            write_frame(&mut stream, &auth_finish_response).expect("write auth finish response");

            let open =
                read_next_request(&mut stream, &mut buffer, ClientOperationCode::SessionOpen);
            let open_header = crate::network::parse_request_header(&open).expect("parse open");
            assert_eq!(open_header.op_code, ClientOperationCode::SessionOpen);
            let open_response = ProtocolHeader {
                protocol_version: PROTOCOL_VERSION,
                header_len: HEADER_SIZE as u8,
                op_code: ClientOperationCode::SessionOpen,
                flags: FLAG_RESPONSE,
                status_code: ProtocolStatusCode::Ok,
                reserved: 0,
                request_id: open_header.request_id,
                session_id: 88,
            }
            .encode(&[]);
            write_frame(&mut stream, &open_response).expect("write open response");

            let describe = read_next_request(
                &mut stream,
                &mut buffer,
                ClientOperationCode::SessionDescribe,
            );
            let describe_header =
                crate::network::parse_request_header(&describe).expect("parse describe");
            assert_eq!(
                describe_header.op_code,
                ClientOperationCode::SessionDescribe
            );
            assert_eq!(describe_header.session_id, 88);
            let mut describe_body = Vec::new();
            describe_body.extend_from_slice(&4096u64.to_be_bytes());
            describe_body.extend_from_slice(&0u16.to_be_bytes());
            describe_body.extend_from_slice(&0u16.to_be_bytes());
            describe_body.extend_from_slice(&[9u8; 16]);
            let describe_response = ProtocolHeader {
                protocol_version: PROTOCOL_VERSION,
                header_len: HEADER_SIZE as u8,
                op_code: ClientOperationCode::SessionDescribe,
                flags: FLAG_RESPONSE,
                status_code: ProtocolStatusCode::Ok,
                reserved: 0,
                request_id: describe_header.request_id,
                session_id: 88,
            }
            .encode(&describe_body);
            write_frame(&mut stream, &describe_response).expect("write describe response");

            let read = read_next_request(&mut stream, &mut buffer, ClientOperationCode::ReadAt);
            let read_header = crate::network::parse_request_header(&read).expect("parse read");
            assert_eq!(read_header.op_code, ClientOperationCode::ReadAt);
            assert_eq!(read_header.session_id, 88);
            let read_response = ProtocolHeader {
                protocol_version: PROTOCOL_VERSION,
                header_len: HEADER_SIZE as u8,
                op_code: ClientOperationCode::ReadAt,
                flags: FLAG_RESPONSE,
                status_code: ProtocolStatusCode::Ok,
                reserved: 0,
                request_id: read_header.request_id,
                session_id: 88,
            }
            .encode(&[0, b'O', b'K']);
            write_frame(&mut stream, &read_response).expect("write read response");
            thread::sleep(Duration::from_millis(100));
        });

        let connection = staged_connection(&format!("zydn://{address}"), 77);
        connection
            .connect()
            .expect("initial connection should succeed");
        let session = DiskSession::new_with_auto_reconnect(
            connection.clone(),
            77,
            default_runtime_config_handle(),
            AuthCredentials::from_claim_code(claim_code).expect("credentials should parse"),
            SessionMetadata {
                disk_size_bytes: 4096,
                read_only: false,
                backend_id: [9u8; 16],
            },
        )
        .expect("reconnecting session should build");

        let (result_tx, result_rx) = std::sync::mpsc::channel();
        let read_session = session.clone();
        let reader = thread::spawn(move || {
            let mut buffer = [0u8; 2];
            let result = read_session.read_at(0, &mut buffer).map(|_| buffer);
            result_tx.send(result).expect("send read result");
        });
        let read_result = result_rx
            .recv_timeout(Duration::from_secs(2))
            .expect("read should complete after reconnect")
            .expect("read should succeed after reconnect");
        assert_eq!(&read_result, b"OK");
        reader.join().expect("reader should join");
        assert_eq!(session.session_id(), 88);
        assert!(session.try_diagnostic_snapshot().reconnect_generation >= 2);
        session.close().expect("session close should succeed");
        let _ = connection.close();
        server.join().expect("server should join");
    }

    #[test]
    fn reconnecting_disk_session_marks_only_itself_terminal_on_metadata_mismatch() {
        let claim_code =
            "A1b2C3d4E5f6G7h8abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ab";
        let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
        let address = listener
            .local_addr()
            .expect("local address should be available");
        let server = thread::spawn(move || {
            let (mut first, _) = listener.accept().expect("initial connection should arrive");
            expect_client_hello(&mut first);
            drop(first);

            let (mut stream, _) = listener.accept().expect("reconnect should arrive");
            expect_client_hello(&mut stream);
            let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
            serve_reconnect_open_with_metadata(&mut stream, &mut buffer, 2, 88, 8192, false);
            thread::sleep(Duration::from_millis(100));
        });

        let connection = staged_connection(&format!("zydn://{address}"), 77);
        connection
            .connect()
            .expect("initial connection should succeed");
        let session = DiskSession::new_with_auto_reconnect(
            connection.clone(),
            77,
            default_runtime_config_handle(),
            AuthCredentials::from_claim_code(claim_code).expect("credentials should parse"),
            SessionMetadata {
                disk_size_bytes: 4096,
                read_only: false,
                backend_id: [9u8; 16],
            },
        )
        .expect("reconnecting session should build");

        let deadline = std::time::Instant::now() + Duration::from_secs(2);
        while !session.is_terminal() {
            assert!(
                std::time::Instant::now() < deadline,
                "metadata mismatch should terminate the logical session"
            );
            thread::sleep(Duration::from_millis(1));
        }
        assert!(!session.is_reconnecting());
        assert_eq!(
            session.ensure_usable(),
            Err(NetworkClientError::InvalidState(
                "reconnect_metadata_mismatch"
            ))
        );

        session.close().expect("terminal session should close");
        let _ = connection.close();
        server.join().expect("server should join");
    }

    #[test]
    fn reconnecting_disk_session_retries_temporary_open_rejection_on_same_connection() {
        let claim_code =
            "A1b2C3d4E5f6G7h8abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ab";
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
        let address = listener
            .local_addr()
            .expect("local address should be available");
        let server = thread::spawn(move || {
            let (mut first, _) = listener.accept().expect("initial connection should arrive");
            expect_client_hello(&mut first);
            thread::sleep(Duration::from_millis(25));
            drop(first);

            let (mut stream, _) = listener.accept().expect("reconnect should arrive");
            expect_client_hello(&mut stream);
            let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
            serve_reconnect_open_rejected(&mut stream, &mut buffer);
            serve_reconnect_open(&mut stream, &mut buffer, 3, 88);
            thread::sleep(Duration::from_millis(100));
        });

        let connection = staged_connection(&format!("zydn://{address}"), 77);
        connection
            .connect()
            .expect("initial connection should succeed");
        let session = DiskSession::new_with_auto_reconnect(
            connection.clone(),
            77,
            default_runtime_config_handle(),
            AuthCredentials::from_claim_code(claim_code).expect("credentials should parse"),
            SessionMetadata {
                disk_size_bytes: 4096,
                read_only: false,
                backend_id: [9u8; 16],
            },
        )
        .expect("reconnecting session should build");

        let deadline = std::time::Instant::now() + Duration::from_secs(2);
        while session.session_id() != 88 {
            assert!(
                std::time::Instant::now() < deadline,
                "temporary open rejection should be retried"
            );
            thread::sleep(Duration::from_millis(1));
        }
        assert_eq!(session.session_id(), 88);
        assert_eq!(session.try_diagnostic_snapshot().reconnect_attempt_count, 1);

        session.close().expect("session close should succeed");
        let _ = connection.close();
        server.join().expect("server should join");
    }

    #[test]
    fn reconnecting_disk_session_close_wakes_blocked_io() {
        let claim_code =
            "A1b2C3d4E5f6G7h8abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ab";
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
        let address = listener
            .local_addr()
            .expect("local address should be available");
        let server = thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("initial connection should arrive");
            expect_client_hello(&mut stream);
            thread::sleep(Duration::from_millis(25));
        });

        let connection = staged_connection(&format!("zydn://{address}"), 77);
        connection
            .connect()
            .expect("initial connection should succeed");
        let session = DiskSession::new_with_auto_reconnect(
            connection.clone(),
            77,
            default_runtime_config_handle(),
            AuthCredentials::from_claim_code(claim_code).expect("credentials should parse"),
            SessionMetadata {
                disk_size_bytes: 4096,
                read_only: false,
                backend_id: [9u8; 16],
            },
        )
        .expect("reconnecting session should build");

        let read_session = session.clone();
        let reader = thread::spawn(move || {
            let mut buffer = [0u8; 2];
            read_session.read_at(0, &mut buffer)
        });
        thread::sleep(Duration::from_millis(60));
        session.close().expect("session close should succeed");
        let error = reader
            .join()
            .expect("reader should join")
            .expect_err("blocked read should be cancelled by close");
        assert_eq!(error, NetworkClientError::SessionUnavailable);
        assert!(session.is_closed());
        let _ = connection.close();
        server.join().expect("server should join");
    }

    #[test]
    fn reconnecting_disk_sessions_share_one_physical_reconnect() {
        let first_claim =
            "A1b2C3d4E5f6G7h8abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ab";
        let second_claim =
            "B1b2C3d4E5f6G7h8abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ab";
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
        let address = listener
            .local_addr()
            .expect("local address should be available");
        let (drop_tx, drop_rx) = std::sync::mpsc::channel();
        let server = thread::spawn(move || {
            let (mut initial, _) = listener.accept().expect("initial connection should arrive");
            expect_client_hello(&mut initial);
            drop_rx.recv().expect("disconnect signal should arrive");
            drop(initial);

            let (mut stream, _) = listener.accept().expect("one reconnect should arrive");
            expect_client_hello(&mut stream);
            let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
            serve_reconnect_open(&mut stream, &mut buffer, 2, 88);
            serve_reconnect_open(&mut stream, &mut buffer, 3, 89);

            for _ in 0..2 {
                let read = read_next_request(&mut stream, &mut buffer, ClientOperationCode::ReadAt);
                let header = crate::network::parse_request_header(&read).expect("parse read");
                assert!(matches!(header.session_id, 88 | 89));
                let data = if header.session_id == 88 { b"A" } else { b"B" };
                let response = ProtocolHeader {
                    protocol_version: PROTOCOL_VERSION,
                    header_len: HEADER_SIZE as u8,
                    op_code: ClientOperationCode::ReadAt,
                    flags: FLAG_RESPONSE,
                    status_code: ProtocolStatusCode::Ok,
                    reserved: 0,
                    request_id: header.request_id,
                    session_id: header.session_id,
                }
                .encode(&[0, data[0]]);
                write_frame(&mut stream, &response).expect("write read response");
            }
            thread::sleep(Duration::from_millis(50));
        });

        let connection = staged_connection(&format!("zydn://{address}"), 77);
        connection
            .begin_session_open()
            .expect("begin second initial session");
        connection
            .finish_session_open(78)
            .expect("finish second initial session");
        connection
            .connect()
            .expect("initial connection should succeed");
        let runtime = GatewayRuntime::new(connection.clone());
        let metadata = SessionMetadata {
            disk_size_bytes: 4096,
            read_only: false,
            backend_id: [9u8; 16],
        };
        let first = DiskSession::new_with_auto_reconnect_in_runtime(
            connection.clone(),
            77,
            default_runtime_config_handle(),
            AuthCredentials::from_claim_code(first_claim).expect("first credentials should parse"),
            metadata,
            runtime.clone(),
        )
        .expect("first session should build");
        let second = DiskSession::new_with_auto_reconnect_in_runtime(
            connection.clone(),
            78,
            default_runtime_config_handle(),
            AuthCredentials::from_claim_code(second_claim)
                .expect("second credentials should parse"),
            metadata,
            runtime.clone(),
        )
        .expect("second session should build");

        drop_tx.send(()).expect("disconnect signal should send");
        let deadline = std::time::Instant::now() + Duration::from_secs(2);
        while (first.session_id(), second.session_id()) != (88, 89) {
            assert!(
                std::time::Instant::now() < deadline,
                "both sessions should be restored"
            );
            thread::sleep(Duration::from_millis(1));
        }
        let first_reader = thread::spawn({
            let first = first.clone();
            move || {
                let mut value = [0u8; 1];
                first.read_at(0, &mut value).map(|_| value)
            }
        });
        let second_reader = thread::spawn({
            let second = second.clone();
            move || {
                let mut value = [0u8; 1];
                second.read_at(0, &mut value).map(|_| value)
            }
        });

        assert_eq!(
            first_reader.join().expect("first reader should join"),
            Ok(*b"A")
        );
        assert_eq!(
            second_reader.join().expect("second reader should join"),
            Ok(*b"B")
        );
        assert_eq!(first.session_id(), 88);
        assert_eq!(second.session_id(), 89);
        let first_snapshot = first.try_diagnostic_snapshot();
        let second_snapshot = second.try_diagnostic_snapshot();
        assert_eq!(
            first_snapshot.reconnect_generation,
            second_snapshot.reconnect_generation
        );
        assert_eq!(first_snapshot.reconnect_attempt_count, 1);
        assert_eq!(second_snapshot.reconnect_attempt_count, 1);

        first.close().expect("first close should succeed");
        second.close().expect("second close should succeed");
        runtime.close();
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
