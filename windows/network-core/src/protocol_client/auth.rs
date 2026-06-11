use super::error::ProtocolClientError;
use super::wire::{
    AUTH_ALGO_VERSION_V1, AUTH_CHALLENGE_TOKEN_MIN_BYTES, AUTH_FINISH_RESPONSE_BYTES,
    AUTH_PROOF_BYTES, AUTH_SALT_BYTES, ClientOperationCode, DISK_ID_BYTES, ProtocolHeader,
    decode_success_response,
};

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct AuthStartRequest {
    pub disk_id: String,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct AuthStartResponse {
    pub algo_version: u8,
    pub ttl_seconds: u16,
    pub salt: [u8; AUTH_SALT_BYTES],
    pub challenge_token: Vec<u8>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct AuthFinishRequest {
    pub challenge_token: Vec<u8>,
    pub proof: [u8; AUTH_PROOF_BYTES],
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct AuthFinishResponse {
    pub auth_id: u64,
}

impl AuthStartRequest {
    pub fn encode_request(&self, request_id: u64) -> Result<Vec<u8>, ProtocolClientError> {
        let body = encode_disk_id(&self.disk_id)?;
        Ok(
            ProtocolHeader::new_request(ClientOperationCode::AuthStart, request_id, 0)?
                .encode(&body),
        )
    }
}

impl AuthStartResponse {
    pub fn decode_response(
        payload: &[u8],
        expected_request_id: u64,
    ) -> Result<Self, ProtocolClientError> {
        let (_, body) = decode_success_response(
            payload,
            ClientOperationCode::AuthStart,
            expected_request_id,
            Some(0),
        )?;
        decode_auth_start_response_body(body)
    }
}

impl AuthFinishRequest {
    pub fn encode_request(&self, request_id: u64) -> Result<Vec<u8>, ProtocolClientError> {
        if self.challenge_token.len() < AUTH_CHALLENGE_TOKEN_MIN_BYTES
            || self.challenge_token.len() > u16::MAX as usize
        {
            return Err(ProtocolClientError::InvalidBody("challenge_token_len"));
        }

        let mut body = vec![0u8; 2 + self.challenge_token.len() + AUTH_PROOF_BYTES];
        body[0..2].copy_from_slice(&(self.challenge_token.len() as u16).to_be_bytes());
        body[2..2 + self.challenge_token.len()].copy_from_slice(&self.challenge_token);
        body[2 + self.challenge_token.len()..].copy_from_slice(&self.proof);
        Ok(
            ProtocolHeader::new_request(ClientOperationCode::AuthFinish, request_id, 0)?
                .encode(&body),
        )
    }

    pub fn decode_response(
        payload: &[u8],
        expected_request_id: u64,
    ) -> Result<AuthFinishResponse, ProtocolClientError> {
        let (_, body) = decode_success_response(
            payload,
            ClientOperationCode::AuthFinish,
            expected_request_id,
            Some(0),
        )?;
        if body.len() != AUTH_FINISH_RESPONSE_BYTES {
            return Err(ProtocolClientError::InvalidBody("auth_finish_response_len"));
        }

        let auth_id = u64::from_be_bytes(body.try_into().expect("slice length fixed"));
        if auth_id == 0 {
            return Err(ProtocolClientError::InvalidBody("auth_id"));
        }

        Ok(AuthFinishResponse { auth_id })
    }
}

fn encode_disk_id(disk_id: &str) -> Result<[u8; DISK_ID_BYTES], ProtocolClientError> {
    let bytes = disk_id.as_bytes();
    if bytes.len() != DISK_ID_BYTES {
        return Err(ProtocolClientError::InvalidDiskId);
    }
    if !bytes.iter().copied().all(is_ascii_alphanumeric) {
        return Err(ProtocolClientError::InvalidDiskId);
    }

    let mut encoded = [0u8; DISK_ID_BYTES];
    encoded.copy_from_slice(bytes);
    Ok(encoded)
}

fn decode_auth_start_response_body(body: &[u8]) -> Result<AuthStartResponse, ProtocolClientError> {
    if body.len() < 21 {
        return Err(ProtocolClientError::InvalidBody("auth_start_response_len"));
    }

    let algo_version = body[0];
    let ttl_seconds = u16::from_be_bytes(body[1..3].try_into().expect("slice length fixed"));
    if algo_version != AUTH_ALGO_VERSION_V1 {
        return Err(ProtocolClientError::InvalidBody("algo_version"));
    }
    if ttl_seconds == 0 {
        return Err(ProtocolClientError::InvalidBody("ttl_seconds"));
    }

    let mut salt = [0u8; AUTH_SALT_BYTES];
    salt.copy_from_slice(&body[3..19]);

    let challenge_token_len =
        u16::from_be_bytes(body[19..21].try_into().expect("slice length fixed")) as usize;
    if challenge_token_len < AUTH_CHALLENGE_TOKEN_MIN_BYTES {
        return Err(ProtocolClientError::InvalidBody("challenge_token_len"));
    }
    if body.len() != 21 + challenge_token_len {
        return Err(ProtocolClientError::InvalidBody("auth_start_response_len"));
    }

    Ok(AuthStartResponse {
        algo_version,
        ttl_seconds,
        salt,
        challenge_token: body[21..].to_vec(),
    })
}

fn is_ascii_alphanumeric(byte: u8) -> bool {
    byte.is_ascii_alphanumeric()
}
