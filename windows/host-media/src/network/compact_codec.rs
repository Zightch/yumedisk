use std::sync::Arc;

use compact::CompactError;
use compact::ErrorKind;
use network_core::CodecError;
use network_core::EncodedPayload;
use network_core::PayloadCodec;

/// Shared adapter from the compact codec handle to the `network-core` port.
///
/// The adapter owns no policy or cache state of its own. Every call reads the
/// shared [`compact::CompactSession`] handle, so switching cache/compression on
/// that handle is immediately visible to version advertisement and codec calls.
pub struct CompactCodec {
    session: Arc<compact::CompactSession>,
}

impl CompactCodec {
    pub fn new(session: Arc<compact::CompactSession>) -> Self {
        Self { session }
    }

    pub fn session(&self) -> &Arc<compact::CompactSession> {
        &self.session
    }
}

impl PayloadCodec for CompactCodec {
    fn advertised_versions(&self) -> Vec<u16> {
        self.session.advertised_versions()
    }

    fn encode(
        &self,
        version: u16,
        input: &[u8],
        bandwidth_gbps: Option<f64>,
    ) -> Result<EncodedPayload, CodecError> {
        self.session
            .encode(version, input, bandwidth_gbps)
            .map(|(compress, payload)| EncodedPayload { compress, payload })
            .map_err(|error| map_encode_error(version, error))
    }

    fn decode(
        &self,
        version: u16,
        encoded: &EncodedPayload,
        expected_len: usize,
    ) -> Result<Vec<u8>, CodecError> {
        self.session
            .decode(version, encoded.compress, &encoded.payload, expected_len)
            .map_err(|error| map_decode_error(version, encoded.compress, error))
    }
}

/// Encode-side mapping. Input/policy boundary errors are caller-visible
/// `InvalidInput`; internal encoder failures stay `EncodeFailed`. Encoding
/// never produces an unsupported wire code, so `UnknownCodec` is an internal
/// failure rather than `UnsupportedCompress`.
fn map_encode_error(version: u16, error: CompactError) -> CodecError {
    match error.kind() {
        ErrorKind::UnsupportedVersion => CodecError::UnsupportedVersion(version),
        kind if is_encode_invalid_input_kind(kind) => CodecError::InvalidInput(error_detail(&error)),
        _ => CodecError::EncodeFailed(error_detail(&error)),
    }
}

/// Decode-side mapping. Peer wire malformation (length, body, zstd, transform)
/// is uniformly `DecodeFailed` without parsing human-readable messages. Only
/// the caller-provided `expected_len` boundary maps to `InvalidInput`.
fn map_decode_error(version: u16, compress: u8, error: CompactError) -> CodecError {
    match error.kind() {
        ErrorKind::UnsupportedVersion => CodecError::UnsupportedVersion(version),
        ErrorKind::UnknownCodec => CodecError::UnsupportedCompress { version, compress },
        ErrorKind::InvalidExpectedLength => CodecError::InvalidInput(error_detail(&error)),
        _ => CodecError::DecodeFailed(error_detail(&error)),
    }
}

fn is_encode_invalid_input_kind(kind: ErrorKind) -> bool {
    matches!(
        kind,
        ErrorKind::RawTooLarge
            | ErrorKind::EmptyInput
            | ErrorKind::NotSolidByte
            | ErrorKind::InvalidTransform
    )
}

fn error_detail(error: &CompactError) -> String {
    format!("{}: {}", error.kind_label(), error.message())
}

#[cfg(test)]
mod tests {
    use super::*;
    use network_core::test_support::MockGateway;
    use network_core::test_support::MockGatewayConfig;
    use network_core::test_support::test_runtime;
    use network_core::LogicalSessionId;

    fn sample_payload() -> Vec<u8> {
        (0..16_384)
            .map(|index| ((index * 31 + 17) % 251) as u8)
            .collect()
    }

    #[test]
    fn compact_codec_tracks_shared_session_switches_and_roundtrips() {
        let session = Arc::new(compact::CompactSession::new(true, true));
        let codec = CompactCodec::new(Arc::clone(&session));
        assert!(Arc::ptr_eq(codec.session(), &session));
        assert_eq!(codec.advertised_versions(), vec![0, 1, 2, 3]);

        let input = sample_payload();
        let combinations = [
            (false, false, vec![0]),
            (true, false, vec![0]),
            (false, true, vec![0, 1, 2]),
            (true, true, vec![0, 1, 2, 3]),
        ];
        for (cache_enabled, compression_enabled, expected_versions) in combinations {
            session.set_cache_enabled(cache_enabled);
            session.set_compression_enabled(compression_enabled);
            assert_eq!(codec.advertised_versions(), expected_versions);

            assert_eq!(
                codec.encode(0, &input, None),
                Err(CodecError::UnsupportedVersion(0))
            );
            assert_eq!(
                codec.decode(
                    0,
                    &EncodedPayload {
                        compress: 0,
                        payload: input.clone(),
                    },
                    input.len(),
                ),
                Err(CodecError::UnsupportedVersion(0))
            );

            for version in 1..=3u16 {
                let encoded = codec
                    .encode(version, &input, Some(1.5))
                    .expect("encode should succeed");
                let decoded = codec
                    .decode(version, &encoded, input.len())
                    .expect("decode should succeed");
                assert_eq!(decoded, input, "version {version} should roundtrip");
            }
        }
    }

    #[test]
    fn compact_codec_maps_compact_errors_to_stable_categories() {
        let codec = CompactCodec::new(Arc::new(compact::CompactSession::new(true, true)));

        assert_eq!(
            codec.encode(4, b"data", None),
            Err(CodecError::UnsupportedVersion(4))
        );
        assert_eq!(
            codec.decode(
                4,
                &EncodedPayload {
                    compress: 0,
                    payload: vec![1],
                },
                1,
            ),
            Err(CodecError::UnsupportedVersion(4))
        );
        assert!(matches!(
            codec.encode(1, &vec![0u8; compact::MAX_RAW_BYTES + 1], None),
            Err(CodecError::InvalidInput(_))
        ));
        assert!(matches!(
            codec.decode(
                1,
                &EncodedPayload {
                    compress: 0,
                    payload: Vec::new(),
                },
                0,
            ),
            Err(CodecError::InvalidInput(_))
        ));
        assert_eq!(
            codec.decode(
                2,
                &EncodedPayload {
                    compress: 4,
                    payload: vec![1, 2],
                },
                2,
            ),
            Err(CodecError::UnsupportedCompress {
                version: 2,
                compress: 4,
            })
        );
        let error = codec
            .decode(
                1,
                &EncodedPayload {
                    compress: 0,
                    payload: vec![1, 2],
                },
                3,
            )
            .expect_err("raw length mismatch should fail");
        match error {
            CodecError::DecodeFailed(detail) => {
                assert!(
                    detail.contains("length_mismatch"),
                    "detail should retain compact kind label: {detail}"
                );
            }
            other => panic!("unexpected decode error: {other:?}"),
        }
        let error = codec
            .decode(
                1,
                &EncodedPayload {
                    compress: 1,
                    payload: vec![0xAB; 32],
                },
                32,
            )
            .expect_err("invalid zstd body should fail");
        match error {
            CodecError::DecodeFailed(detail) => {
                assert!(
                    detail.contains("decompress_failed"),
                    "detail should retain compact kind label: {detail}"
                );
            }
            other => panic!("unexpected decode error: {other:?}"),
        }
    }

    #[test]
    fn compact_codec_encode_maps_unknown_and_unsupported_without_wire_codes() {
        let codec = CompactCodec::new(Arc::new(compact::CompactSession::new(true, true)));
        assert_eq!(
            codec.encode(4, b"data", None),
            Err(CodecError::UnsupportedVersion(4))
        );
        assert_eq!(
            codec.encode(0, b"data", None),
            Err(CodecError::UnsupportedVersion(0))
        );

        let unknown = map_encode_error(
            1,
            CompactError::new(ErrorKind::UnknownCodec, "unknown compression code 4"),
        );
        match unknown {
            CodecError::EncodeFailed(detail) => {
                assert!(detail.contains("unknown_codec"), "detail: {detail}");
            }
            other => panic!("encode unknown code must be EncodeFailed, got {other:?}"),
        }

        let unavailable = map_encode_error(
            2,
            CompactError::new(ErrorKind::EncoderUnavailable, "zstd unavailable"),
        );
        match unavailable {
            CodecError::EncodeFailed(detail) => {
                assert!(detail.contains("encoder_unavailable"), "detail: {detail}");
            }
            other => panic!("encoder failure must be EncodeFailed, got {other:?}"),
        }

        let too_large = map_encode_error(
            3,
            CompactError::new(ErrorKind::RawTooLarge, "raw payload too large"),
        );
        assert!(matches!(too_large, CodecError::InvalidInput(_)));
        let misaligned = map_encode_error(
            2,
            CompactError::new(ErrorKind::InvalidTransform, "misaligned"),
        );
        assert!(matches!(misaligned, CodecError::InvalidInput(_)));
        let body_too_large = map_encode_error(
            2,
            CompactError::new(ErrorKind::BodyTooLarge, "encoded body too large"),
        );
        assert!(matches!(body_too_large, CodecError::EncodeFailed(_)));
    }

    #[test]
    fn compact_codec_decode_maps_unknown_code_and_wire_errors() {
        let codec = CompactCodec::new(Arc::new(compact::CompactSession::new(true, true)));
        assert_eq!(
            codec.decode(
                2,
                &EncodedPayload {
                    compress: 4,
                    payload: vec![1, 2],
                },
                2,
            ),
            Err(CodecError::UnsupportedCompress {
                version: 2,
                compress: 4,
            })
        );
        assert_eq!(
            codec.decode(
                1,
                &EncodedPayload {
                    compress: 3,
                    payload: vec![1, 2],
                },
                2,
            ),
            Err(CodecError::UnsupportedCompress {
                version: 1,
                compress: 3,
            })
        );
        assert_eq!(
            codec.decode(
                4,
                &EncodedPayload {
                    compress: 0,
                    payload: vec![1, 2],
                },
                2,
            ),
            Err(CodecError::UnsupportedVersion(4))
        );
        assert_eq!(
            codec.decode(
                1,
                &EncodedPayload {
                    compress: 0,
                    payload: vec![1, 2],
                },
                0,
            ),
            Err(CodecError::InvalidInput(
                "invalid_expected_length: invalid expected length 0".to_owned()
            ))
        );

        // Peer wire malformations all map to DecodeFailed.
        let malformed = [
            (0u8, vec![1, 2], 3usize),          // raw length mismatch
            (compact::CODEC_SOLID_BYTE, vec![1, 2], 8), // solid body too long
            (compact::CODEC_SOLID_BYTE, vec![], 8),     // solid body missing
            (compact::CODEC_ZSTD3, vec![0x28, 0xB5, 0x2F, 0xFD], 16),
            (compact::CODEC_ZSTD3, vec![0xAB; 32], 32),
        ];
        for (compress, payload, expected_len) in malformed {
            let error = codec
                .decode(
                    1,
                    &EncodedPayload { compress, payload },
                    expected_len,
                )
                .expect_err("malformed body should fail");
            assert!(
                matches!(error, CodecError::DecodeFailed(_)),
                "compress {compress} should map to DecodeFailed, got {error:?}"
            );
        }
    }

    #[test]
    fn compact_codec_decode_does_not_parse_error_text() {
        let error = map_decode_error(
            2,
            compact::CODEC_ZSTD1,
            CompactError::new(
                ErrorKind::LengthMismatch,
                "decoded length is 99, expected 42",
            ),
        );
        match error {
            CodecError::DecodeFailed(detail) => {
                assert!(detail.contains("length_mismatch"), "detail: {detail}");
            }
            other => panic!("length mismatch must be DecodeFailed, got {other:?}"),
        }
        assert_eq!(
            map_decode_error(
                2,
                4,
                CompactError::new(ErrorKind::UnknownCodec, "version 2 does not allow code 4")
            ),
            CodecError::UnsupportedCompress {
                version: 2,
                compress: 4,
            }
        );
        assert_eq!(
            map_decode_error(
                5,
                compact::CODEC_RAW,
                CompactError::new(ErrorKind::UnsupportedVersion, "unsupported version")
            ),
            CodecError::UnsupportedVersion(5)
        );
    }

    #[test]
    fn compact_codec_renegotiates_network_session_with_same_handle() {
        let gateway = MockGateway::start(MockGatewayConfig::new(
            "ABCDEFGHIJKLMNOP",
            64 * 1024,
            false,
        ))
        .expect("gateway should start");
        let runtime = test_runtime();
        let session_handle = Arc::new(compact::CompactSession::new(true, true));
        let codec = Arc::new(CompactCodec::new(Arc::clone(&session_handle)));
        let session = runtime
            .open_session(gateway.open_request(LogicalSessionId::new(1), codec.clone()))
            .expect("session should open");
        assert_eq!(session.compact_version(), Some(3));

        session_handle.set_cache_enabled(false);
        assert_eq!(codec.advertised_versions(), vec![0, 1, 2]);
        session.refresh_compact().expect("refresh should succeed");
        assert_eq!(session.compact_version(), Some(2));
        let solid = vec![0x5Au8; 4096];
        session.write_at(0, &solid).expect("write should succeed");
        let mut output = vec![0u8; solid.len()];
        session.read_at(0, &mut output).expect("read should succeed");
        assert_eq!(output, solid);

        session_handle.set_compression_enabled(false);
        assert_eq!(codec.advertised_versions(), vec![0]);
        session.refresh_compact().expect("refresh should succeed");
        assert_eq!(session.compact_version(), Some(0));
        let mixed: Vec<u8> = (0..256).map(|index| (index % 251) as u8).collect();
        session.write_at(512, &mixed).expect("write should succeed");
        let mut output = vec![0u8; mixed.len()];
        session.read_at(512, &mut output).expect("read should succeed");
        assert_eq!(output, mixed);

        session.close().expect("close should succeed");
        runtime.close_all();
    }
}
