use std::sync::Arc;

use super::connection_authenticator::AuthGrant;
use super::error::NetworkClientError;
use super::gateway_connection::GatewayConnection;
use super::protocol_client::ProtocolClientError;
use super::protocol_client::ProtocolStatusCode;
use super::protocol_client::SessionOpenRequest;
use super::protocol_client::SessionOpenResponse;

#[derive(Debug, Clone)]
pub struct SessionOpener {
    connection: Arc<GatewayConnection>,
}

impl SessionOpener {
    pub fn new(connection: Arc<GatewayConnection>) -> Self {
        Self { connection }
    }

    pub fn open(&self, grant: &AuthGrant) -> Result<u64, NetworkClientError> {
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
        if let Err(error) = self.connection.finish_session_open(response.session_id) {
            self.connection.fail_session_open();
            return Err(error);
        }
        self.connection.consume_auth_grant(grant.auth_id());

        Ok(response.session_id)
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
        other => NetworkClientError::Protocol(other),
    }
}

#[cfg(test)]
mod tests {
    use super::SessionOpener;
    use crate::network::AuthGrant;
    use crate::network::ClientOperationCode;
    use crate::network::FLAG_RESPONSE;
    use crate::network::GatewayConnection;
    use crate::network::HEADER_SIZE;
    use crate::network::PROTOCOL_VERSION;
    use crate::network::ProtocolHeader;
    use crate::network::ProtocolStatusCode;
    use crate::network::TransportEndpoint;
    use crate::network::expect_client_hello;
    use crate::network::transport_client::MAX_FRAME_PAYLOAD_BYTES;
    use crate::network::transport_client::read_frame_into;
    use crate::network::transport_client::write_frame;
    use std::net::TcpListener;
    use std::thread;
    use std::time::Duration;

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
                crate::network::parse_request_header(&request).expect("parse session open");
            assert_eq!(header.op_code, ClientOperationCode::SessionOpen);
            assert_eq!(&request[HEADER_SIZE..], &88u64.to_be_bytes());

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
            thread::sleep(Duration::from_millis(20));
        });

        let connection =
            GatewayConnection::new_test_plaintext(TransportEndpoint::new(address.to_string()));
        connection.connect().expect("connect should succeed");
        let opener = SessionOpener::new(connection.clone());
        let grant = AuthGrant::new(disk_id, 88).expect("grant should build");
        connection
            .register_auth_grant(grant.auth_id(), grant.disk_id().to_string())
            .expect("register auth grant should succeed");

        let session_id = opener.open(&grant).expect("open should succeed");
        assert_eq!(session_id, 77);
        assert!(connection.is_session_active(77));
        assert_eq!(connection.phase_name(), "idle");

        connection.close().expect("close should succeed");
        server.join().expect("server should join");
    }

    #[test]
    fn session_open_requires_a_live_connection_or_server_response() {
        let connection =
            GatewayConnection::new_test_plaintext(TransportEndpoint::new("127.0.0.1:1"));
        let opener = SessionOpener::new(connection);
        let grant = AuthGrant::new("A1b2C3d4E5f6G7h8", 88).expect("grant should build");

        let error = opener.open(&grant).expect_err("open should fail");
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
                crate::network::parse_request_header(&request).expect("parse session open");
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

        let connection =
            GatewayConnection::new_test_plaintext(TransportEndpoint::new(address.to_string()));
        connection.connect().expect("connect should succeed");
        let opener = SessionOpener::new(connection.clone());
        let grant = AuthGrant::new(disk_id, 88).expect("grant should build");
        connection
            .register_auth_grant(grant.auth_id(), grant.disk_id().to_string())
            .expect("register auth grant should succeed");

        let error = opener.open(&grant).expect_err("open should fail");
        assert_eq!(error.to_string(), "open-rejected");
        assert_eq!(connection.auth_grant_count(), 1);

        connection.close().expect("close should succeed");
        server.join().expect("server should join");
    }
}
