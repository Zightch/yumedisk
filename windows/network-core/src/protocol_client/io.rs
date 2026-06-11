use std::io::Cursor;

use crate::runtime_config::NetworkRuntimeConfig;

use super::error::ProtocolClientError;
use super::wire::{
    ClientOperationCode, IO_COMPRESS_RAW, IO_COMPRESS_SOLID_BYTE, IO_COMPRESS_ZSTD_1,
    IO_COMPRESS_ZSTD_3, MAX_DATA_PLANE_RAW_BYTES, ProtocolHeader, READ_AT_REQUEST_BODY_BYTES,
    READ_AT_RESPONSE_HEADER_BYTES, WRITE_AT_REQUEST_HEADER_BYTES, decode_success_response,
    validate_non_zero_session_id,
};

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ReadAtRequest {
    pub session_id: u64,
    pub offset: u64,
    pub length: u32,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ReadAtResponse {
    pub data: Vec<u8>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct WriteAtRequest {
    pub session_id: u64,
    pub offset: u64,
    pub data: Vec<u8>,
}

impl ReadAtRequest {
    pub fn encode_request(&self, request_id: u64) -> Result<Vec<u8>, ProtocolClientError> {
        validate_non_zero_session_id(self.session_id)?;
        validate_io_length(self.length)?;

        let mut body = [0u8; READ_AT_REQUEST_BODY_BYTES];
        body[0..8].copy_from_slice(&self.offset.to_be_bytes());
        body[8..12].copy_from_slice(&self.length.to_be_bytes());
        Ok(
            ProtocolHeader::new_request(ClientOperationCode::ReadAt, request_id, self.session_id)?
                .encode(&body),
        )
    }
}

impl ReadAtResponse {
    pub fn decode_response(
        payload: &[u8],
        expected_request_id: u64,
        expected_session_id: u64,
        expected_length: u32,
    ) -> Result<Self, ProtocolClientError> {
        let (_, body) = decode_success_response(
            payload,
            ClientOperationCode::ReadAt,
            expected_request_id,
            Some(expected_session_id),
        )?;
        if body.len() < READ_AT_RESPONSE_HEADER_BYTES {
            return Err(ProtocolClientError::InvalidBody("read_response_body"));
        }
        Ok(Self {
            data: decode_data_plane_payload(
                body[0],
                &body[READ_AT_RESPONSE_HEADER_BYTES..],
                expected_length,
                DataPlaneDecodeLabels {
                    compress: "read_response_compress",
                    payload_length: "read_response_payload_length",
                    body_length: "read_response_length",
                    decompress: "read_response_decompress",
                },
            )?,
        })
    }
}

impl WriteAtRequest {
    pub fn encode_request_with_config(
        &self,
        request_id: u64,
        config: NetworkRuntimeConfig,
    ) -> Result<Vec<u8>, ProtocolClientError> {
        validate_non_zero_session_id(self.session_id)?;
        let length = u32::try_from(self.data.len())
            .map_err(|_| ProtocolClientError::InvalidBody("write_length"))?;
        validate_io_length(length)?;
        let (compress, payload) = encode_data_plane_payload_with_config(&self.data, config);

        let mut body = vec![0u8; WRITE_AT_REQUEST_HEADER_BYTES + payload.len()];
        body[0..8].copy_from_slice(&self.offset.to_be_bytes());
        body[8..12].copy_from_slice(&length.to_be_bytes());
        body[12] = compress;
        body[13..].copy_from_slice(&payload);
        Ok(
            ProtocolHeader::new_request(ClientOperationCode::WriteAt, request_id, self.session_id)?
                .encode(&body),
        )
    }

    pub fn decode_response(
        payload: &[u8],
        expected_request_id: u64,
        expected_session_id: u64,
    ) -> Result<(), ProtocolClientError> {
        let (_, body) = decode_success_response(
            payload,
            ClientOperationCode::WriteAt,
            expected_request_id,
            Some(expected_session_id),
        )?;
        if !body.is_empty() {
            return Err(ProtocolClientError::InvalidBody("write_response_body"));
        }
        Ok(())
    }
}

fn validate_io_length(length: u32) -> Result<(), ProtocolClientError> {
    if length == 0 || length > MAX_DATA_PLANE_RAW_BYTES {
        return Err(ProtocolClientError::InvalidBody("io_length"));
    }
    Ok(())
}

fn encode_data_plane_payload_with_config(
    data: &[u8],
    config: NetworkRuntimeConfig,
) -> (u8, Vec<u8>) {
    if data.is_empty() {
        return (IO_COMPRESS_RAW, Vec::new());
    }
    if is_solid_byte_payload(data) {
        return (IO_COMPRESS_SOLID_BYTE, vec![data[0]]);
    }
    if !config.compression_enabled {
        return (IO_COMPRESS_RAW, data.to_vec());
    }

    let compressed = if data.len() < 1024 {
        None
    } else if data.len() < 4096 {
        try_zstd_payload(data, IO_COMPRESS_ZSTD_1, 1)
    } else {
        try_zstd_payload(data, IO_COMPRESS_ZSTD_3, 3)
    };
    compressed.unwrap_or_else(|| (IO_COMPRESS_RAW, data.to_vec()))
}

fn try_zstd_payload(data: &[u8], compress: u8, level: i32) -> Option<(u8, Vec<u8>)> {
    let encoded = zstd::stream::encode_all(Cursor::new(data), level).ok()?;
    if encoded.len() > MAX_DATA_PLANE_RAW_BYTES as usize {
        return None;
    }

    let savings = data.len().checked_sub(encoded.len())?;
    if savings < minimum_compression_savings(data.len()) {
        return None;
    }

    Some((compress, encoded))
}

fn minimum_compression_savings(raw_len: usize) -> usize {
    let percent = (raw_len * 5).div_ceil(100);
    64.max(percent)
}

fn is_solid_byte_payload(data: &[u8]) -> bool {
    data.iter().all(|byte| *byte == data[0])
}

#[derive(Clone, Copy)]
struct DataPlaneDecodeLabels {
    compress: &'static str,
    payload_length: &'static str,
    body_length: &'static str,
    decompress: &'static str,
}

fn decode_data_plane_payload(
    compress: u8,
    payload: &[u8],
    expected_length: u32,
    labels: DataPlaneDecodeLabels,
) -> Result<Vec<u8>, ProtocolClientError> {
    validate_io_length(expected_length)
        .map_err(|_| ProtocolClientError::InvalidBody(labels.body_length))?;
    if payload.len() > MAX_DATA_PLANE_RAW_BYTES as usize {
        return Err(ProtocolClientError::InvalidBody(labels.payload_length));
    }

    let expected_length = expected_length as usize;
    match compress {
        IO_COMPRESS_RAW => {
            if payload.len() != expected_length {
                return Err(ProtocolClientError::InvalidBody(labels.body_length));
            }
            Ok(payload.to_vec())
        }
        IO_COMPRESS_ZSTD_1 | IO_COMPRESS_ZSTD_3 => {
            let decoded = zstd::stream::decode_all(Cursor::new(payload))
                .map_err(|_| ProtocolClientError::InvalidBody(labels.decompress))?;
            if decoded.len() != expected_length {
                return Err(ProtocolClientError::InvalidBody(labels.body_length));
            }
            Ok(decoded)
        }
        IO_COMPRESS_SOLID_BYTE => {
            if payload.len() != 1 {
                return Err(ProtocolClientError::InvalidBody(labels.body_length));
            }
            Ok(vec![payload[0]; expected_length])
        }
        _ => Err(ProtocolClientError::InvalidBody(labels.compress)),
    }
}
