use std::fmt;

use crate::error::NetworkClientError;
use crate::types::MAX_DATA_PLANE_RAW_BYTES;

pub const COMPRESS_RAW: u8 = 0;
pub const COMPRESS_SOLID_BYTE: u8 = 255;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct EncodedPayload {
    pub compress: u8,
    pub payload: Vec<u8>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum CodecError {
    InvalidInput(String),
    UnsupportedVersion(u16),
    UnsupportedCompress { version: u16, compress: u8 },
    EncodeFailed(String),
    DecodeFailed(String),
    LengthMismatch { expected: usize, actual: usize },
}

impl fmt::Display for CodecError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::InvalidInput(detail) => write!(f, "invalid codec input: {detail}"),
            Self::UnsupportedVersion(version) => write!(f, "unsupported compact version {version}"),
            Self::UnsupportedCompress { version, compress } => {
                write!(
                    f,
                    "compress code {compress} unsupported for compact version {version}"
                )
            }
            Self::EncodeFailed(detail) => write!(f, "encode failed: {detail}"),
            Self::DecodeFailed(detail) => write!(f, "decode failed: {detail}"),
            Self::LengthMismatch { expected, actual } => {
                write!(f, "length mismatch: expected {expected}, got {actual}")
            }
        }
    }
}

impl std::error::Error for CodecError {}

/// Thread-safe codec port injected by the application.
///
/// Version 0 is implemented natively by `network-core` as raw or solid-byte
/// payloads. Every version greater than zero is delegated to this port.
pub trait PayloadCodec: Send + Sync {
    fn advertised_versions(&self) -> Vec<u16>;

    fn encode(
        &self,
        version: u16,
        input: &[u8],
        bandwidth_gbps: Option<f64>,
    ) -> Result<EncodedPayload, CodecError>;

    fn decode(
        &self,
        version: u16,
        encoded: &EncodedPayload,
        expected_len: usize,
    ) -> Result<Vec<u8>, CodecError>;
}

pub(crate) fn compress_allowed(version: u16, compress: u8) -> bool {
    if version == 0 {
        matches!(compress, COMPRESS_RAW | COMPRESS_SOLID_BYTE)
    } else if version == 1 {
        matches!(compress, 0 | 1 | 2 | 255)
    } else {
        matches!(compress, 0 | 1 | 2 | 3 | 5 | 6 | 255)
    }
}

fn encode_solid_or_raw(input: &[u8]) -> EncodedPayload {
    if input.iter().all(|byte| *byte == input[0]) {
        EncodedPayload {
            compress: COMPRESS_SOLID_BYTE,
            payload: vec![input[0]],
        }
    } else {
        EncodedPayload {
            compress: COMPRESS_RAW,
            payload: input.to_vec(),
        }
    }
}

pub(crate) fn encode_payload(
    codec: &dyn PayloadCodec,
    version: u16,
    input: &[u8],
    bandwidth_gbps: Option<f64>,
) -> Result<EncodedPayload, NetworkClientError> {
    if input.is_empty() || input.len() > MAX_DATA_PLANE_RAW_BYTES {
        return Err(NetworkClientError::InvalidIo("codec_input"));
    }
    let encoded = if version == 0 {
        encode_solid_or_raw(input)
    } else {
        codec
            .encode(version, input, bandwidth_gbps)
            .map_err(codec_encode_error)?
    };
    validate_encoded_shape(version, input.len(), encoded.compress, &encoded.payload)?;
    Ok(encoded)
}

pub(crate) fn decode_payload(
    codec: &dyn PayloadCodec,
    version: u16,
    compress: u8,
    payload: &[u8],
    expected_len: usize,
) -> Result<Vec<u8>, NetworkClientError> {
    if expected_len == 0 || expected_len > MAX_DATA_PLANE_RAW_BYTES {
        return Err(NetworkClientError::Protocol(
            "data-plane decoded length out of range".to_owned(),
        ));
    }
    validate_encoded_shape(version, expected_len, compress, payload)?;
    let decoded = if version == 0 {
        match compress {
            COMPRESS_RAW => payload.to_vec(),
            COMPRESS_SOLID_BYTE => vec![payload[0]; expected_len],
            _ => unreachable!("validated native codec"),
        }
    } else {
        let encoded = EncodedPayload {
            compress,
            payload: payload.to_vec(),
        };
        codec
            .decode(version, &encoded, expected_len)
            .map_err(codec_decode_error)?
    };
    if decoded.len() != expected_len {
        return Err(NetworkClientError::Protocol(
            "decoded payload length does not match requested length".to_owned(),
        ));
    }
    Ok(decoded)
}

fn validate_encoded_shape(
    version: u16,
    raw_len: usize,
    compress: u8,
    payload: &[u8],
) -> Result<(), NetworkClientError> {
    if !compress_allowed(version, compress) {
        return Err(NetworkClientError::CompressionVersionMismatch);
    }
    if payload.is_empty() || payload.len() > MAX_DATA_PLANE_RAW_BYTES {
        return Err(NetworkClientError::Protocol(
            "encoded payload length out of range".to_owned(),
        ));
    }
    if compress == COMPRESS_RAW && payload.len() != raw_len {
        return Err(NetworkClientError::Protocol(
            "raw encoded payload length mismatch".to_owned(),
        ));
    }
    if compress == COMPRESS_SOLID_BYTE && payload.len() != 1 {
        return Err(NetworkClientError::Protocol(
            "solid encoded payload must contain one byte".to_owned(),
        ));
    }
    Ok(())
}

fn codec_encode_error(error: CodecError) -> NetworkClientError {
    match error {
        CodecError::UnsupportedVersion(_) | CodecError::UnsupportedCompress { .. } => {
            NetworkClientError::CompressionVersionMismatch
        }
        other => NetworkClientError::InvalidIo(match other {
            CodecError::InvalidInput(_) => "codec_input",
            CodecError::LengthMismatch { .. } => "codec_length",
            _ => "codec_encode",
        }),
    }
}

fn codec_decode_error(error: CodecError) -> NetworkClientError {
    match error {
        CodecError::UnsupportedVersion(_) | CodecError::UnsupportedCompress { .. } => {
            NetworkClientError::CompressionVersionMismatch
        }
        _ => NetworkClientError::Protocol(format!("codec decode: {error}")),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    struct EchoCodec;

    impl PayloadCodec for EchoCodec {
        fn advertised_versions(&self) -> Vec<u16> {
            vec![0, 1, 2]
        }

        fn encode(
            &self,
            _version: u16,
            input: &[u8],
            _bandwidth_gbps: Option<f64>,
        ) -> Result<EncodedPayload, CodecError> {
            Ok(EncodedPayload {
                compress: 1,
                payload: input.to_vec(),
            })
        }

        fn decode(
            &self,
            _version: u16,
            encoded: &EncodedPayload,
            _expected_len: usize,
        ) -> Result<Vec<u8>, CodecError> {
            Ok(encoded.payload.clone())
        }
    }

    #[test]
    fn version_zero_is_native_raw_or_solid() {
        let raw = encode_payload(&EchoCodec, 0, &[1, 2, 3], None).unwrap();
        assert_eq!(raw.compress, COMPRESS_RAW);
        assert_eq!(raw.payload, vec![1, 2, 3]);
        let solid = encode_payload(&EchoCodec, 0, &[7; 32], None).unwrap();
        assert_eq!(solid.compress, COMPRESS_SOLID_BYTE);
        assert_eq!(solid.payload, vec![7]);
        assert_eq!(
            decode_payload(&EchoCodec, 0, COMPRESS_RAW, &[1, 2, 3], 3).unwrap(),
            vec![1, 2, 3]
        );
        assert_eq!(
            decode_payload(&EchoCodec, 0, COMPRESS_SOLID_BYTE, &[9], 4).unwrap(),
            vec![9, 9, 9, 9]
        );
        assert!(decode_payload(&EchoCodec, 0, COMPRESS_RAW, &[1], 2).is_err());
        assert!(decode_payload(&EchoCodec, 0, COMPRESS_SOLID_BYTE, &[1, 2], 2).is_err());
        assert!(encode_payload(&EchoCodec, 0, &[], None).is_err());
        assert!(
            encode_payload(
                &EchoCodec,
                0,
                &vec![0u8; MAX_DATA_PLANE_RAW_BYTES + 1],
                None
            )
            .is_err()
        );
    }

    #[test]
    fn positive_versions_use_injected_port_and_validate_shapes() {
        let encoded = encode_payload(&EchoCodec, 2, &[1, 2, 3], Some(0.5)).unwrap();
        assert_eq!(encoded.compress, 1);
        assert_eq!(encoded.payload, vec![1, 2, 3]);
        assert_eq!(
            decode_payload(&EchoCodec, 2, 1, &[1, 2, 3], 3).unwrap(),
            vec![1, 2, 3]
        );
        assert!(matches!(
            decode_payload(&EchoCodec, 2, 4, &[1], 1),
            Err(NetworkClientError::CompressionVersionMismatch)
        ));
        assert!(matches!(
            decode_payload(&EchoCodec, 2, 3, &[1; 10], 5),
            Err(NetworkClientError::Protocol(_))
        ));
        assert!(decode_payload(&EchoCodec, 2, 1, &[1, 2], 3).is_err());
        assert!(decode_payload(&EchoCodec, 2, COMPRESS_SOLID_BYTE, &[1, 2], 2).is_err());
        assert!(decode_payload(&EchoCodec, 2, 1, &[], 2).is_err());
        assert!(validate_encoded_shape(2, 2, COMPRESS_RAW, &[0]).is_err());
        assert!(!compress_allowed(0, 1));
        assert!(compress_allowed(1, 2));
        assert!(!compress_allowed(1, 3));
        assert!(compress_allowed(2, 3));
        assert!(compress_allowed(2, 5));
        assert!(compress_allowed(2, 6));
        assert!(!compress_allowed(2, 4));
        assert!(compress_allowed(3, 255));
    }
}
