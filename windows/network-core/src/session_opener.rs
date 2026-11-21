use std::sync::Arc;

use super::connection_authenticator::AuthGrant;
use super::error::NetworkClientError;
use super::gateway_connection::GatewayConnection;
use super::protocol_client::CompactRenegotiateRequest;
use super::protocol_client::CompactRenegotiateResponse;
use super::protocol_client::ProtocolClientError;
use super::protocol_client::ProtocolStatusCode;
use super::protocol_client::SESSION_CLOSE_REASON_NORMAL_CLOSE;
use super::protocol_client::SessionCloseNotice;
use super::protocol_client::SessionOpenRequest;
use super::protocol_client::SessionOpenResponse;
use super::protocol_client::SessionPauseRequest;
use super::protocol_client::SessionPauseResponse;
use super::protocol_client::SessionResumeRequest;
use super::protocol_client::SessionResumeResponse;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SessionOpenInfo {
    pub session_id: u64,
    pub selected_compact_version: u16,
    pub server_compact_versions: Vec<u16>,
    pub warning: u8,
}

#[derive(Debug, Clone)]
pub struct SessionOpener {
    connection: Arc<GatewayConnection>,
}

/// 客户端按挂载的 cache 开关决定 compact 广告集：cache 关用版本 2，cache 开
/// 用版本 3；两者都保留版本 1 作为旧服务端的降级，版本 0 始终在集合里。
pub fn compact_versions_for_cache(cache_enabled: bool) -> Vec<u16> {
    let mut versions = vec![compact::VERSION_RAW];
    for version in compact::supported_versions() {
        if !cache_enabled && *version > compact::VERSION_V2 {
            continue;
        }
        versions.push(*version);
    }
    versions
}

impl SessionOpener {
    pub fn new(connection: Arc<GatewayConnection>) -> Self {
        Self { connection }
    }

    /// 打开会话后立刻重协商并恢复：open 本身不带压缩版本，会话在 Resume 之前
    /// 只处于 Paused(v0)。
    pub fn open(
        &self,
        grant: &AuthGrant,
        compact_versions: &[u16],
    ) -> Result<SessionOpenInfo, NetworkClientError> {
        self.connection.begin_session_open()?;

        let request_id = self.connection.allocate_request_id();
        let payload = SessionOpenRequest {
            auth_id: grant.auth_id(),
        }
        .encode_request(request_id)
        .map_err(NetworkClientError::Protocol)?;
        let response_payload = match self
            .connection
            .send_urgent_control_request_and_wait(payload)
        {
            Ok(payload) => payload,
            Err(error) => {
                self.connection.fail_session_open();
                return Err(error);
            }
        };
        let response = match SessionOpenResponse::decode_response(&response_payload, request_id)
            .map_err(map_session_open_error(grant.disk_id()))
        {
            Ok(response) => response,
            Err(error) => {
                self.connection.fail_session_open();
                if should_discard_auth_grant(&error) {
                    self.connection.discard_auth_grant(grant.auth_id());
                }
                return Err(error);
            }
        };
        if let Err(error) = self
            .connection
            .finish_session_open_with_compact_version(response.session_id, compact::VERSION_RAW)
        {
            self.connection.fail_session_open();
            return Err(error);
        }
        self.connection.consume_auth_grant(grant.auth_id());

        let result = self
            .renegotiate(response.session_id, compact_versions)
            .and_then(|info| {
                self.resume(response.session_id)?;
                Ok(info)
            });
        if let Err(error) = result {
            let _ = self
                .connection
                .send_session_close_notice_and_wait(SessionCloseNotice {
                    session_id: response.session_id,
                    reason_code: SESSION_CLOSE_REASON_NORMAL_CLOSE,
                });
            self.connection.clear_session(response.session_id);
            return Err(error);
        }
        result
    }

    pub fn pause(&self, session_id: u64) -> Result<(), NetworkClientError> {
        let request_id = self.connection.allocate_request_id();
        let payload = SessionPauseRequest { session_id }
            .encode_request(request_id)
            .map_err(NetworkClientError::Protocol)?;
        let response_payload = self
            .connection
            .send_urgent_control_request_and_wait(payload)?;
        SessionPauseResponse::decode_response(&response_payload, request_id, session_id)
            .map_err(NetworkClientError::Protocol)?;
        Ok(())
    }

    pub fn resume(&self, session_id: u64) -> Result<(), NetworkClientError> {
        let request_id = self.connection.allocate_request_id();
        let payload = SessionResumeRequest { session_id }
            .encode_request(request_id)
            .map_err(NetworkClientError::Protocol)?;
        let response_payload = self
            .connection
            .send_urgent_control_request_and_wait(payload)?;
        SessionResumeResponse::decode_response(&response_payload, request_id, session_id)
            .map_err(NetworkClientError::Protocol)?;
        Ok(())
    }

    /// 只在 Paused 下调用。响应到达后客户端先更新版本，再允许 Resume。
    pub fn renegotiate(
        &self,
        session_id: u64,
        compact_versions: &[u16],
    ) -> Result<SessionOpenInfo, NetworkClientError> {
        let request_id = self.connection.allocate_request_id();
        let payload = CompactRenegotiateRequest {
            session_id,
            compact_versions: compact_versions.to_vec(),
        }
        .encode_request(request_id)
        .map_err(NetworkClientError::Protocol)?;
        let response_payload = self
            .connection
            .send_urgent_control_request_and_wait(payload)?;
        let response =
            CompactRenegotiateResponse::decode_response(&response_payload, request_id, session_id)
                .map_err(NetworkClientError::Protocol)?;
        if !self
            .connection
            .set_session_compact_version(session_id, response.selected_compact_version)
        {
            return Err(NetworkClientError::InvalidState("session_id"));
        }
        Ok(SessionOpenInfo {
            session_id,
            selected_compact_version: response.selected_compact_version,
            server_compact_versions: response.server_compact_versions,
            warning: response.warning,
        })
    }
}

fn should_discard_auth_grant(error: &NetworkClientError) -> bool {
    matches!(
        error,
        NetworkClientError::UnauthorizedDisk { .. } | NetworkClientError::SessionUnavailable
    )
}

fn map_session_open_error<'a>(
    disk_id: &'a str,
) -> impl FnOnce(ProtocolClientError) -> NetworkClientError + 'a {
    move |error| match error {
        ProtocolClientError::GatewayStatus(ProtocolStatusCode::ErrAuthIdInvalid)
        | ProtocolClientError::GatewayStatus(ProtocolStatusCode::ErrAuthIdExpired) => {
            NetworkClientError::UnauthorizedDisk {
                disk_id: disk_id.to_string(),
            }
        }
        ProtocolClientError::GatewayStatus(ProtocolStatusCode::ErrInvalidRequest) => {
            NetworkClientError::InvalidState("session_open")
        }
        ProtocolClientError::GatewayStatus(ProtocolStatusCode::ErrSessionOpenRejected) => {
            NetworkClientError::OpenRejected
        }
        ProtocolClientError::GatewayStatus(ProtocolStatusCode::ErrCompressionVersionMismatch) => {
            NetworkClientError::CompressionVersionMismatch
        }
        other => NetworkClientError::Protocol(other),
    }
}

#[cfg(test)]
mod tests {
    use super::SessionOpener;
    use crate::connection_authenticator::AuthGrant;
    use crate::gateway_connection::GatewayConnection;
    use crate::hello_client::expect_client_hello;
    use crate::protocol_client::ClientOperationCode;
    use crate::protocol_client::FLAG_RESPONSE;
    use crate::protocol_client::HEADER_SIZE;
    use crate::protocol_client::PROTOCOL_VERSION;
    use crate::protocol_client::ProtocolHeader;
    use crate::protocol_client::ProtocolStatusCode;
    use crate::transport_client::MAX_FRAME_PAYLOAD_BYTES;
    use crate::transport_client::read_frame_into;
    use crate::transport_client::write_frame;
    use std::net::TcpListener;
    use std::thread;
    use std::time::Duration;

    #[test]
    fn cache_profile_selects_compact_versions() {
        assert_eq!(
            super::compact_versions_for_cache(false),
            vec![
                compact::VERSION_RAW,
                compact::VERSION_V1,
                compact::VERSION_V2
            ]
        );
        assert_eq!(
            super::compact_versions_for_cache(true),
            vec![
                compact::VERSION_RAW,
                compact::VERSION_V1,
                compact::VERSION_V2,
                compact::VERSION_V3,
            ]
        );
    }

    #[test]
    fn session_open_returns_session_id_after_authorization() {
        let disk_id = "A1b2C3d4E5f6G7h8";
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
        let address = listener.local_addr().expect("local addr should succeed");

        let server = thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("accept should succeed");
            expect_client_hello(&mut stream);
            let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];

            let request = read_frame_into(&mut stream, &mut buffer)
                .expect("read session open should succeed")
                .to_vec();
            let header =
                crate::protocol_client::parse_request_header(&request).expect("parse session open");
            assert_eq!(header.op_code, ClientOperationCode::SessionOpen);
            assert_eq!(&request[HEADER_SIZE..HEADER_SIZE + 8], &88u64.to_be_bytes());
            assert_eq!(request.len(), HEADER_SIZE + 8);

            let response = ProtocolHeader {
                protocol_version: PROTOCOL_VERSION,
                header_len: HEADER_SIZE as u8,
                op_code: ClientOperationCode::SessionOpen,
                flags: FLAG_RESPONSE,
                status_code: ProtocolStatusCode::Ok,
                reserved: 0,
                request_id: header.request_id,
                session_id: 77,
            }
            .encode(&[]);
            write_frame(&mut stream, &response).expect("write session open response");

            let renegotiate = read_frame_into(&mut stream, &mut buffer)
                .expect("read renegotiate should succeed")
                .to_vec();
            let renegotiate_header = crate::protocol_client::parse_request_header(&renegotiate)
                .expect("parse renegotiate");
            assert_eq!(
                renegotiate_header.op_code,
                ClientOperationCode::CompactRenegotiate
            );
            assert_eq!(renegotiate_header.session_id, 77);
            let mut renegotiate_body = Vec::new();
            renegotiate_body.extend_from_slice(&1u16.to_be_bytes());
            renegotiate_body.push(2);
            renegotiate_body.push(0);
            renegotiate_body.extend_from_slice(&0u16.to_be_bytes());
            renegotiate_body.extend_from_slice(&1u16.to_be_bytes());
            let renegotiate_response = ProtocolHeader {
                protocol_version: PROTOCOL_VERSION,
                header_len: HEADER_SIZE as u8,
                op_code: ClientOperationCode::CompactRenegotiate,
                flags: FLAG_RESPONSE,
                status_code: ProtocolStatusCode::Ok,
                reserved: 0,
                request_id: renegotiate_header.request_id,
                session_id: 77,
            }
            .encode(&renegotiate_body);
            write_frame(&mut stream, &renegotiate_response).expect("write renegotiate response");

            let resume = read_frame_into(&mut stream, &mut buffer)
                .expect("read resume should succeed")
                .to_vec();
            let resume_header =
                crate::protocol_client::parse_request_header(&resume).expect("parse resume");
            assert_eq!(resume_header.op_code, ClientOperationCode::SessionResume);
            assert_eq!(resume_header.session_id, 77);
            let resume_response = ProtocolHeader {
                protocol_version: PROTOCOL_VERSION,
                header_len: HEADER_SIZE as u8,
                op_code: ClientOperationCode::SessionResume,
                flags: FLAG_RESPONSE,
                status_code: ProtocolStatusCode::Ok,
                reserved: 0,
                request_id: resume_header.request_id,
                session_id: 77,
            }
            .encode(&[]);
            write_frame(&mut stream, &resume_response).expect("write resume response");
            thread::sleep(Duration::from_millis(20));
        });

        let connection = GatewayConnection::new_test_plaintext(&format!("zydn://{address}"));
        connection.connect().expect("connect should succeed");
        let opener = SessionOpener::new(connection.clone());
        let grant = AuthGrant::new(disk_id, 88).expect("grant should build");
        connection
            .register_auth_grant(grant.auth_id(), grant.disk_id().to_string())
            .expect("register auth grant should succeed");

        let open_info = opener
            .open(&grant, &super::compact_versions_for_cache(false))
            .expect("open should succeed");
        assert_eq!(open_info.session_id, 77);
        assert_eq!(open_info.selected_compact_version, 1);
        assert_eq!(open_info.server_compact_versions, vec![0, 1]);
        assert_eq!(open_info.warning, 0);
        assert!(connection.is_session_active(77));
        assert_eq!(connection.phase_name(), "idle");

        connection.close().expect("close should succeed");
        server.join().expect("server should join");
    }

    #[test]
    fn session_open_requires_a_live_connection_or_server_response() {
        let connection = GatewayConnection::new_test_plaintext("zydn://127.0.0.1:1");
        let opener = SessionOpener::new(connection);
        let grant = AuthGrant::new("A1b2C3d4E5f6G7h8", 88).expect("grant should build");

        let error = opener
            .open(&grant, &super::compact_versions_for_cache(false))
            .expect_err("open should fail");
        assert_eq!(error.to_string(), "session-unavailable");
    }

    #[test]
    fn session_open_maps_reject_status_to_open_rejected() {
        let disk_id = "A1b2C3d4E5f6G7h8";
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
        let address = listener.local_addr().expect("local addr should succeed");

        let server = thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("accept should succeed");
            expect_client_hello(&mut stream);
            let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];

            let request = read_frame_into(&mut stream, &mut buffer)
                .expect("read session open should succeed")
                .to_vec();
            let header =
                crate::protocol_client::parse_request_header(&request).expect("parse session open");
            assert_eq!(header.op_code, ClientOperationCode::SessionOpen);

            let response = ProtocolHeader {
                protocol_version: PROTOCOL_VERSION,
                header_len: HEADER_SIZE as u8,
                op_code: ClientOperationCode::SessionOpen,
                flags: FLAG_RESPONSE,
                status_code: ProtocolStatusCode::ErrSessionOpenRejected,
                reserved: 0,
                request_id: header.request_id,
                session_id: 0,
            }
            .encode(&[]);
            write_frame(&mut stream, &response).expect("write session open reject response");
            thread::sleep(Duration::from_millis(20));
        });

        let connection = GatewayConnection::new_test_plaintext(&format!("zydn://{address}"));
        connection.connect().expect("connect should succeed");
        let opener = SessionOpener::new(connection.clone());
        let grant = AuthGrant::new(disk_id, 88).expect("grant should build");
        connection
            .register_auth_grant(grant.auth_id(), grant.disk_id().to_string())
            .expect("register auth grant should succeed");

        let error = opener
            .open(&grant, &super::compact_versions_for_cache(false))
            .expect_err("open should fail");
        assert_eq!(error.to_string(), "open-rejected");
        assert_eq!(connection.auth_grant_count(), 1);

        connection.close().expect("close should succeed");
        server.join().expect("server should join");
    }
}
