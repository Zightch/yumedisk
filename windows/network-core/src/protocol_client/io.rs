use compact::{CompactContext, CompactError, VERSION_RAW, VERSION_V1, VERSION_V2, VERSION_V3};

use super::error::ProtocolClientError;
use super::wire::{
    ClientOperationCode, HEADER_SIZE, IO_COMPRESS_RAW, IO_COMPRESS_SOLID_BYTE,
    MAX_DATA_PLANE_RAW_BYTES, ProtocolHeader, READ_AT_REQUEST_BODY_BYTES,
    READ_AT_RESPONSE_HEADER_BYTES, WRITE_AT_REQUEST_HEADER_BYTES, decode_success_response,
    validate_non_zero_session_id,
};

use crate::runtime_config::NetworkRuntimeConfig;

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
        Self::decode_response_for_version(
            payload,
            expected_request_id,
            expected_session_id,
            expected_length,
            VERSION_V1,
        )
    }

    pub fn decode_response_with_context(
        payload: &[u8],
        expected_request_id: u64,
        expected_session_id: u64,
        expected_length: u32,
        compact_version: u16,
        context: &mut CompactContext,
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
            data: decode_data_plane_payload_with_context(
                body[0],
                &body[READ_AT_RESPONSE_HEADER_BYTES..],
                expected_length,
                compact_version,
                context,
                DataPlaneDecodeLabels {
                    compress: "read_response_compress",
                    payload_length: "read_response_payload_length",
                    body_length: "read_response_length",
                    decompress: "read_response_decompress",
                },
            )?,
        })
    }

    pub fn decode_response_for_version(
        payload: &[u8],
        expected_request_id: u64,
        expected_session_id: u64,
        expected_length: u32,
        compact_version: u16,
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
            data: decode_data_plane_payload_for_version(
                body[0],
                &body[READ_AT_RESPONSE_HEADER_BYTES..],
                expected_length,
                compact_version,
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
        self.encode_request_with_version(request_id, config, VERSION_V1)
    }

    pub fn encode_request_with_context_and_bandwidth(
        &self,
        request_id: u64,
        config: NetworkRuntimeConfig,
        compact_version: u16,
        context: &mut CompactContext,
        gbps: Option<f64>,
    ) -> Result<Vec<u8>, ProtocolClientError> {
        validate_non_zero_session_id(self.session_id)?;
        let length = u32::try_from(self.data.len())
            .map_err(|_| ProtocolClientError::InvalidBody("write_length"))?;
        validate_io_length(length)?;
        let (compress, payload) = encode_data_plane_payload_with_context(
            &self.data,
            config,
            compact_version,
            context,
            gbps,
        )?;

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

    pub fn encode_request_with_context(
        &self,
        request_id: u64,
        config: NetworkRuntimeConfig,
        compact_version: u16,
        context: &mut CompactContext,
    ) -> Result<Vec<u8>, ProtocolClientError> {
        validate_non_zero_session_id(self.session_id)?;
        let length = u32::try_from(self.data.len())
            .map_err(|_| ProtocolClientError::InvalidBody("write_length"))?;
        validate_io_length(length)?;
        let (compress, payload) = encode_data_plane_payload_with_context(
            &self.data,
            config,
            compact_version,
            context,
            None,
        )?;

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

    pub fn encode_request_with_version(
        &self,
        request_id: u64,
        config: NetworkRuntimeConfig,
        compact_version: u16,
    ) -> Result<Vec<u8>, ProtocolClientError> {
        validate_non_zero_session_id(self.session_id)?;
        let length = u32::try_from(self.data.len())
            .map_err(|_| ProtocolClientError::InvalidBody("write_length"))?;
        validate_io_length(length)?;
        let (compress, payload) =
            encode_data_plane_payload_for_version(&self.data, config, compact_version)?;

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

fn encode_data_plane_payload_with_context(
    data: &[u8],
    config: NetworkRuntimeConfig,
    compact_version: u16,
    context: &mut CompactContext,
    gbps: Option<f64>,
) -> Result<(u8, Vec<u8>), ProtocolClientError> {
    if data.is_empty() {
        return Ok((IO_COMPRESS_RAW, Vec::new()));
    }
    if is_solid_byte_payload(data) {
        return Ok((IO_COMPRESS_SOLID_BYTE, vec![data[0]]));
    }
    match compact_version {
        VERSION_RAW => Ok((IO_COMPRESS_RAW, data.to_vec())),
        VERSION_V1 => {
            if !config.compression_enabled {
                return Ok((IO_COMPRESS_RAW, data.to_vec()));
            }
            let encoded = context
                .encode(data)
                .map_err(|_| ProtocolClientError::InvalidBody("write_compress"))?;
            Ok((encoded.code, encoded.body))
        }
        VERSION_V2 | VERSION_V3 => {
            if !config.compression_enabled {
                return Ok((IO_COMPRESS_RAW, data.to_vec()));
            }
            let encoded = context
                .encode_with_bandwidth(data, gbps)
                .map_err(|_| ProtocolClientError::InvalidBody("write_compress"))?;
            Ok((encoded.code, encoded.body))
        }
        _ => Err(ProtocolClientError::InvalidBody("compact_version")),
    }
}

fn encode_data_plane_payload_for_version(
    data: &[u8],
    config: NetworkRuntimeConfig,
    compact_version: u16,
) -> Result<(u8, Vec<u8>), ProtocolClientError> {
    if data.is_empty() {
        return Ok((IO_COMPRESS_RAW, Vec::new()));
    }
    if is_solid_byte_payload(data) {
        return Ok((IO_COMPRESS_SOLID_BYTE, vec![data[0]]));
    }
    match compact_version {
        VERSION_RAW => Ok((IO_COMPRESS_RAW, data.to_vec())),
        VERSION_V1 => {
            if !config.compression_enabled {
                return Ok((IO_COMPRESS_RAW, data.to_vec()));
            }
            let mut context = CompactContext::for_version(compact_version)
                .map_err(|_| ProtocolClientError::InvalidBody("write_compress"))?;
            let encoded = context
                .encode(data)
                .map_err(|_| ProtocolClientError::InvalidBody("write_compress"))?;
            Ok((encoded.code, encoded.body))
        }
        VERSION_V2 | VERSION_V3 => {
            if !config.compression_enabled {
                return Ok((IO_COMPRESS_RAW, data.to_vec()));
            }
            let mut context = CompactContext::for_version(compact_version)
                .map_err(|_| ProtocolClientError::InvalidBody("write_compress"))?;
            let encoded = context
                .encode_with_bandwidth(data, None)
                .map_err(|_| ProtocolClientError::InvalidBody("write_compress"))?;
            Ok((encoded.code, encoded.body))
        }
        _ => Err(ProtocolClientError::InvalidBody("compact_version")),
    }
}

#[derive(Clone, Copy)]
struct DataPlaneDecodeLabels {
    compress: &'static str,
    payload_length: &'static str,
    body_length: &'static str,
    decompress: &'static str,
}

fn decode_data_plane_payload_with_context(
    compress: u8,
    payload: &[u8],
    expected_length: u32,
    compact_version: u16,
    context: &mut CompactContext,
    labels: DataPlaneDecodeLabels,
) -> Result<Vec<u8>, ProtocolClientError> {
    validate_io_length(expected_length)
        .map_err(|_| ProtocolClientError::InvalidBody(labels.body_length))?;
    if payload.len() > MAX_DATA_PLANE_RAW_BYTES as usize {
        return Err(ProtocolClientError::InvalidBody(labels.payload_length));
    }
    let expected_length = expected_length as usize;
    if compress == IO_COMPRESS_SOLID_BYTE && payload.len() != 1 {
        return Err(ProtocolClientError::InvalidBody(labels.body_length));
    }
    // 0 raw / 255 solid 是全局固定的码，任何版本都直接走原生路径，
    // 不从 context 池借 Context（热路径少一次锁）。
    if compress == IO_COMPRESS_RAW || compress == IO_COMPRESS_SOLID_BYTE {
        return decode_raw_or_solid(compress, payload, expected_length, labels);
    }
    match compact_version {
        VERSION_RAW => decode_raw_or_solid(compress, payload, expected_length, labels),
        VERSION_V1 | VERSION_V2 | VERSION_V3 => context
            .decode(compress, payload, expected_length)
            .map_err(|error| ProtocolClientError::InvalidBody(decode_error_label(error, labels))),
        _ => Err(ProtocolClientError::InvalidBody(labels.compress)),
    }
}

fn decode_data_plane_payload_for_version(
    compress: u8,
    payload: &[u8],
    expected_length: u32,
    compact_version: u16,
    labels: DataPlaneDecodeLabels,
) -> Result<Vec<u8>, ProtocolClientError> {
    validate_io_length(expected_length)
        .map_err(|_| ProtocolClientError::InvalidBody(labels.body_length))?;
    if payload.len() > MAX_DATA_PLANE_RAW_BYTES as usize {
        return Err(ProtocolClientError::InvalidBody(labels.payload_length));
    }

    let expected_length = expected_length as usize;
    if compress == IO_COMPRESS_SOLID_BYTE && payload.len() != 1 {
        return Err(ProtocolClientError::InvalidBody(labels.body_length));
    }
    // 0 raw / 255 solid 是全局固定的码，任何版本都直接走原生路径，
    // 不从 context 池借 Context（热路径少一次锁）。
    if compress == IO_COMPRESS_RAW || compress == IO_COMPRESS_SOLID_BYTE {
        return decode_raw_or_solid(compress, payload, expected_length, labels);
    }
    match compact_version {
        VERSION_RAW => decode_raw_or_solid(compress, payload, expected_length, labels),
        VERSION_V1 | VERSION_V2 | VERSION_V3 => {
            let mut context = CompactContext::for_version(compact_version)
                .map_err(|_| ProtocolClientError::InvalidBody(labels.compress))?;
            context
                .decode(compress, payload, expected_length)
                .map_err(|error| {
                    ProtocolClientError::InvalidBody(decode_error_label(error, labels))
                })
        }
        _ => Err(ProtocolClientError::InvalidBody(labels.compress)),
    }
}

fn decode_error_label(error: CompactError, labels: DataPlaneDecodeLabels) -> &'static str {
    match error {
        CompactError::UnknownCodec(_) => labels.compress,
        CompactError::LengthMismatch { .. } | CompactError::InvalidExpectedLength { .. } => {
            labels.body_length
        }
        _ => labels.decompress,
    }
}

fn decode_raw_or_solid(
    compress: u8,
    payload: &[u8],
    expected_length: usize,
    labels: DataPlaneDecodeLabels,
) -> Result<Vec<u8>, ProtocolClientError> {
    match compress {
        IO_COMPRESS_RAW => {
            if payload.len() != expected_length {
                return Err(ProtocolClientError::InvalidBody(labels.body_length));
            }
            Ok(payload.to_vec())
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

fn is_solid_byte_payload(data: &[u8]) -> bool {
    data.iter().all(|byte| *byte == data[0])
}

/// 把排队中的写请求解回 raw，供重协商前清空旧版本编码。返回 `None` 表示该帧
/// 不需要改写（raw / solid）或解不开。
pub(crate) fn rewrite_write_request_to_raw(
    payload: &[u8],
    raw_len: u32,
    version: u16,
) -> Option<Vec<u8>> {
    if payload.len() < HEADER_SIZE + WRITE_AT_REQUEST_HEADER_BYTES || version == VERSION_RAW {
        return None;
    }
    let declared = u32::from_be_bytes(payload[HEADER_SIZE + 8..HEADER_SIZE + 12].try_into().ok()?);
    if declared != raw_len {
        return None;
    }
    let code = payload[HEADER_SIZE + 12];
    if code == IO_COMPRESS_RAW || code == IO_COMPRESS_SOLID_BYTE {
        return None;
    }
    let mut context = CompactContext::for_version(version).ok()?;
    let data = context
        .decode(
            code,
            &payload[HEADER_SIZE + WRITE_AT_REQUEST_HEADER_BYTES..],
            raw_len as usize,
        )
        .ok()?;
    let mut rewritten = payload[..HEADER_SIZE + WRITE_AT_REQUEST_HEADER_BYTES].to_vec();
    rewritten[HEADER_SIZE + 12] = IO_COMPRESS_RAW;
    rewritten.extend_from_slice(&data);
    Some(rewritten)
}
