use std::sync::Arc;
use std::sync::atomic::{AtomicBool, Ordering};
use std::thread;

use compact::{
    CODEC_DELTA_U32_ZSTD1, CODEC_RAW, CODEC_SHUFFLE16_ZSTD1, CODEC_SOLID_BYTE, CODEC_ZSTD1,
    CODEC_ZSTD3, CODEC_ZSTD_HIGH, CompactError, CompactSession, ErrorKind, MAX_RAW_BYTES,
    MAX_VERSION_COUNT, MIN_SAVINGS_BYTES, MIN_SAVINGS_PERCENT, SUPPORTED_VERSIONS, VERSION_RAW,
    VERSION_V1, VERSION_V2, VERSION_V3, ZSTD_HIGH_LEVEL, codec_label,
};

fn assert_send_sync<T: Send + Sync>() {}

fn xorshift_bytes(length: usize, mut state: u64) -> Vec<u8> {
    let mut output = Vec::with_capacity(length + 8);
    while output.len() < length {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        output.extend_from_slice(&state.to_le_bytes());
    }
    output.truncate(length);
    output
}

fn counter_bytes(length: usize) -> Vec<u8> {
    let mut output = Vec::with_capacity(length + 4);
    let mut value = 0u32;
    while output.len() < length {
        output.extend_from_slice(&value.to_le_bytes());
        value += 1;
    }
    output.truncate(length);
    output
}

fn text_bytes(length: usize) -> Vec<u8> {
    let line = b"2026-10-24T12:00:00Z storer read_at offset=0x00000000 len=32768 status=ok\n";
    let mut output = Vec::with_capacity(length + line.len());
    while output.len() < length {
        output.extend_from_slice(line);
    }
    output.truncate(length);
    output
}

fn audio_ramp(length: usize) -> Vec<u8> {
    let mut output = Vec::with_capacity(length);
    let mut value = 0u16;
    while output.len() < length {
        output.extend_from_slice(&value.to_le_bytes());
        value = value.wrapping_add(1);
    }
    output.truncate(length);
    output
}

fn roundtrip(
    session: &CompactSession,
    version: u16,
    input: &[u8],
    gbps: Option<f64>,
) -> (u8, Vec<u8>) {
    let (code, body) = session.encode(version, input, gbps).unwrap();
    let decoded = session.decode(version, code, &body, input.len()).unwrap();
    assert_eq!(decoded, input);
    (code, body)
}

#[test]
fn session_is_send_and_sync() {
    assert_send_sync::<CompactSession>();
}

#[test]
fn protocol_constants_are_stable() {
    assert_eq!(CODEC_RAW, 0);
    assert_eq!(CODEC_ZSTD1, 1);
    assert_eq!(CODEC_ZSTD3, 2);
    assert_eq!(CODEC_ZSTD_HIGH, 3);
    assert_eq!(CODEC_DELTA_U32_ZSTD1, 5);
    assert_eq!(CODEC_SHUFFLE16_ZSTD1, 6);
    assert_eq!(CODEC_SOLID_BYTE, 255);
    assert_eq!(MAX_RAW_BYTES, 65_536);
    assert_eq!(MIN_SAVINGS_BYTES, 64);
    assert_eq!(MIN_SAVINGS_PERCENT, 5);
    assert_eq!(ZSTD_HIGH_LEVEL, 10);
    assert_eq!(VERSION_RAW, 0);
    assert_eq!(VERSION_V1, 1);
    assert_eq!(VERSION_V2, 2);
    assert_eq!(VERSION_V3, 3);
    assert_eq!(MAX_VERSION_COUNT, 64);
    assert_eq!(SUPPORTED_VERSIONS, [VERSION_V1, VERSION_V2, VERSION_V3]);
    assert_eq!(codec_label(CODEC_RAW), "raw");
    assert_eq!(codec_label(CODEC_ZSTD1), "zstd-1");
    assert_eq!(codec_label(CODEC_ZSTD3), "zstd-3");
    assert_eq!(codec_label(CODEC_ZSTD_HIGH), "zstd-high");
    assert_eq!(codec_label(CODEC_DELTA_U32_ZSTD1), "delta-u32+zstd-1");
    assert_eq!(codec_label(CODEC_SHUFFLE16_ZSTD1), "shuffle16+zstd-1");
    assert_eq!(codec_label(CODEC_SOLID_BYTE), "solid-byte");
    assert_eq!(codec_label(4), "");
}

#[test]
fn advertised_versions_follow_switches() {
    let session = CompactSession::new(false, false);
    assert!(!session.cache_enabled());
    assert!(!session.compression_enabled());
    assert_eq!(session.advertised_versions(), vec![0]);

    session.set_cache_enabled(true);
    assert!(session.cache_enabled());
    assert_eq!(session.advertised_versions(), vec![0]);

    session.set_compression_enabled(true);
    assert!(session.compression_enabled());
    assert_eq!(session.advertised_versions(), vec![0, 1, 2, 3]);

    session.set_cache_enabled(false);
    assert_eq!(session.advertised_versions(), vec![0, 1, 2]);

    session.set_compression_enabled(false);
    assert_eq!(session.advertised_versions(), vec![0]);

    session.set_cache_enabled(true);
    session.set_compression_enabled(true);
    assert_eq!(session.advertised_versions(), vec![0, 1, 2, 3]);
}

#[test]
fn v1_selection_and_roundtrip() {
    let session = CompactSession::new(false, true);
    let small_text = text_bytes(2048);
    assert_eq!(roundtrip(&session, VERSION_V1, &small_text, None).0, CODEC_ZSTD1);
    let large_text = text_bytes(8192);
    assert_eq!(roundtrip(&session, VERSION_V1, &large_text, None).0, CODEC_ZSTD3);
    assert_eq!(
        roundtrip(&session, VERSION_V1, &text_bytes(512), None).0,
        CODEC_RAW
    );
    let random = xorshift_bytes(8192, 0xabcdef);
    let (code, body) = roundtrip(&session, VERSION_V1, &random, None);
    assert_eq!(code, CODEC_RAW);
    assert_eq!(body, random);
    let solid = vec![0x33u8; 4096];
    assert_eq!(roundtrip(&session, VERSION_V1, &solid, None), (CODEC_SOLID_BYTE, vec![0x33]));
}

#[test]
fn v2_v3_selection_transform_and_escape() {
    let session = CompactSession::new(false, true);
    let counter = counter_bytes(4096);
    let (v2_code, _) = roundtrip(&session, VERSION_V2, &counter, Some(0.0));
    assert_eq!(v2_code, CODEC_DELTA_U32_ZSTD1);
    // v2 4 KiB high-bandwidth raw escape; v3 keeps compressing.
    let (v2_high, v2_body) = roundtrip(&session, VERSION_V2, &counter, Some(1.0));
    assert_eq!(v2_high, CODEC_RAW);
    assert_eq!(v2_body, counter);
    let (v3_high, _) = roundtrip(&session, VERSION_V3, &counter, Some(1.0));
    assert_ne!(v3_high, CODEC_RAW);

    // Transform candidate is tried before the raw fallback for long tables.
    let counter_60k = counter_bytes(61440);
    let (code, _) = roundtrip(&session, VERSION_V2, &counter_60k, Some(1.0));
    assert_eq!(code, CODEC_DELTA_U32_ZSTD1);

    let audio = audio_ramp(4096);
    let (v2_audio, _) = roundtrip(&session, VERSION_V2, &audio, Some(0.0));
    assert_eq!(v2_audio, CODEC_SHUFFLE16_ZSTD1);
    let (v2_audio_high, _) = roundtrip(&session, VERSION_V2, &audio, Some(1.0));
    assert_eq!(v2_audio_high, CODEC_RAW);
    let (v3_audio_high, _) = roundtrip(&session, VERSION_V3, &audio, Some(1.0));
    assert_eq!(v3_audio_high, CODEC_SHUFFLE16_ZSTD1);

    let incompressible = xorshift_bytes(32768, 0xfeedface);
    assert_eq!(
        roundtrip(&session, VERSION_V2, &incompressible, None).0,
        CODEC_RAW
    );
    assert_eq!(
        roundtrip(&session, VERSION_V3, &incompressible, None).0,
        CODEC_RAW
    );
    let solid = vec![0x33u8; 4096];
    assert_eq!(
        roundtrip(&session, VERSION_V2, &solid, None),
        (CODEC_SOLID_BYTE, vec![0x33])
    );
}

#[test]
fn non_finite_bandwidth_matches_unknown_fallback() {
    let session = CompactSession::new(false, true);
    let inputs = vec![
        counter_bytes(4096),
        audio_ramp(4096),
        text_bytes(8192),
        text_bytes(61440),
    ];
    for version in [VERSION_V2, VERSION_V3] {
        for input in &inputs {
            let unknown = session.encode(version, input, None).unwrap();
            for bandwidth in [
                Some(f64::NAN),
                Some(f64::INFINITY),
                Some(f64::NEG_INFINITY),
                Some(0.0),
                Some(-1.0),
            ] {
                assert_eq!(
                    session.encode(version, input, bandwidth).unwrap(),
                    unknown,
                    "version {version}, bandwidth {bandwidth:?}"
                );
            }
        }
    }
}

#[test]
fn version_code_isolation_rejects_reserved_and_future_codes() {
    let session = CompactSession::new(true, true);
    for version in [VERSION_V1, VERSION_V2, VERSION_V3] {
        assert_eq!(
            session.decode(version, 4, &[1, 2, 3], 4096).unwrap_err().kind(),
            ErrorKind::UnknownCodec
        );
        assert_eq!(
            session.decode(version, 200, &[0], 16).unwrap_err().kind(),
            ErrorKind::UnknownCodec
        );
    }
    for code in [CODEC_ZSTD_HIGH, CODEC_DELTA_U32_ZSTD1, CODEC_SHUFFLE16_ZSTD1] {
        assert_eq!(
            session
                .decode(VERSION_V1, code, &[], 16)
                .unwrap_err()
                .kind(),
            ErrorKind::UnknownCodec
        );
    }
    // Version 2/3 allow codes 3/5/6 at the version gate.
    for code in [CODEC_ZSTD_HIGH, CODEC_DELTA_U32_ZSTD1, CODEC_SHUFFLE16_ZSTD1] {
        let err = session.decode(VERSION_V2, code, &[], 16).unwrap_err();
        assert_eq!(err.kind(), ErrorKind::DecompressFailed);
    }
    assert_eq!(
        session.encode(VERSION_RAW, &[1], None).unwrap_err().kind(),
        ErrorKind::UnsupportedVersion
    );
    assert_eq!(
        session.encode(4, &[1], None).unwrap_err().kind(),
        ErrorKind::UnsupportedVersion
    );
    assert_eq!(
        session.decode(VERSION_RAW, CODEC_RAW, &[1], 1).unwrap_err().kind(),
        ErrorKind::UnsupportedVersion
    );
    assert_eq!(
        session.decode(4, CODEC_RAW, &[1], 1).unwrap_err().kind(),
        ErrorKind::UnsupportedVersion
    );
}

#[test]
fn empty_input_and_sixty_four_kib_boundaries() {
    let session = CompactSession::new(true, true);
    let empty: Vec<u8> = Vec::new();
    for version in [VERSION_V1, VERSION_V2, VERSION_V3] {
        assert_eq!(
            session.encode(version, &empty, None).unwrap(),
            (CODEC_RAW, Vec::new())
        );
        assert_eq!(
            session
                .decode(version, CODEC_RAW, &[], 0)
                .unwrap_err()
                .kind(),
            ErrorKind::InvalidExpectedLength
        );
    }

    let max_solid = vec![0x55u8; MAX_RAW_BYTES];
    for version in [VERSION_V1, VERSION_V2, VERSION_V3] {
        let (code, body) = roundtrip(&session, version, &max_solid, None);
        assert_eq!(code, CODEC_SOLID_BYTE);
        assert_eq!(body, vec![0x55]);
    }
    let max_text = text_bytes(MAX_RAW_BYTES);
    for version in [VERSION_V1, VERSION_V2, VERSION_V3] {
        roundtrip(&session, version, &max_text, None);
    }

    let too_large = vec![1u8; MAX_RAW_BYTES + 1];
    let solid_too_large = vec![7u8; MAX_RAW_BYTES + 1];
    for version in [VERSION_V1, VERSION_V2, VERSION_V3] {
        assert_eq!(
            session.encode(version, &too_large, None).unwrap_err().kind(),
            ErrorKind::RawTooLarge
        );
        assert_eq!(
            session
                .encode(version, &solid_too_large, None)
                .unwrap_err()
                .kind(),
            ErrorKind::RawTooLarge
        );
        assert_eq!(
            session
                .decode(version, CODEC_RAW, &too_large, 1024)
                .unwrap_err()
                .kind(),
            ErrorKind::BodyTooLarge
        );
        assert_eq!(
            session
                .decode(version, CODEC_RAW, &[1], MAX_RAW_BYTES + 1)
                .unwrap_err()
                .kind(),
            ErrorKind::InvalidExpectedLength
        );
    }

    // A 64 KiB incompressible payload must either fit or fall back to raw.
    let random = xorshift_bytes(MAX_RAW_BYTES, 0xcafe_babe);
    let (code, body) = session.encode(VERSION_V1, &random, None).unwrap();
    assert_eq!(code, CODEC_RAW);
    assert_eq!(body.len(), MAX_RAW_BYTES);
    assert_eq!(body, random);
}

#[test]
fn malformed_categories() {
    let session = CompactSession::new(true, true);
    assert_eq!(
        session.decode(VERSION_V2, CODEC_RAW, &[1, 2, 3], 0).unwrap_err().kind(),
        ErrorKind::InvalidExpectedLength
    );
    assert_eq!(
        session.decode(VERSION_V2, CODEC_RAW, &[1, 2, 3], 8).unwrap_err().kind(),
        ErrorKind::LengthMismatch
    );
    assert_eq!(
        session
            .decode(VERSION_V2, CODEC_SOLID_BYTE, &[1, 2], 8)
            .unwrap_err()
            .kind(),
        ErrorKind::TruncatedBody
    );
    assert_eq!(
        session
            .decode(VERSION_V2, CODEC_SOLID_BYTE, &[], 8)
            .unwrap_err()
            .kind(),
        ErrorKind::TruncatedBody
    );
    assert_eq!(
        session
            .decode(VERSION_V2, CODEC_ZSTD3, &[], 16)
            .unwrap_err()
            .kind(),
        ErrorKind::DecompressFailed
    );
    assert_eq!(
        session
            .decode(VERSION_V2, CODEC_ZSTD3, &[0x28, 0xB5, 0x2F, 0xFD], 16)
            .unwrap_err()
            .kind(),
        ErrorKind::DecompressFailed
    );

    // Obtain a valid zstd frame from the production encoder.
    let text = text_bytes(4096);
    let (zstd_code, zstd_body) = session.encode(VERSION_V1, &text, None).unwrap();
    assert_eq!(zstd_code, CODEC_ZSTD3);

    let mut trailing = zstd_body.clone();
    trailing.push(0);
    assert_eq!(
        session
            .decode(VERSION_V1, zstd_code, &trailing, text.len())
            .unwrap_err()
            .kind(),
        ErrorKind::TrailingBytes
    );
    let mut concatenated = zstd_body.clone();
    concatenated.extend_from_slice(&zstd_body);
    assert_eq!(
        session
            .decode(VERSION_V1, zstd_code, &concatenated, text.len())
            .unwrap_err()
            .kind(),
        ErrorKind::TrailingBytes
    );
    assert_eq!(
        session
            .decode(VERSION_V1, zstd_code, &zstd_body, 100)
            .unwrap_err()
            .kind(),
        ErrorKind::OutputTooLarge
    );
    assert_eq!(
        session
            .decode(VERSION_V1, zstd_code, &zstd_body, text.len() + 1)
            .unwrap_err()
            .kind(),
        ErrorKind::LengthMismatch
    );

    let big_window = vec![0x28, 0xB5, 0x2F, 0xFD, 0x00, 0x38, 0x01, 0x00, 0x00];
    let mantissa_window = vec![0x28, 0xB5, 0x2F, 0xFD, 0x00, 0x31, 0x01, 0x00, 0x00];
    for body in [&big_window, &mantissa_window] {
        assert_eq!(
            session
                .decode(VERSION_V2, CODEC_ZSTD1, body, 1)
                .unwrap_err()
                .kind(),
            ErrorKind::DecompressFailed
        );
    }
    let reserved = [0x28, 0xB5, 0x2F, 0xFD, 0x68, 0x00, 0x00, 0x00, 0x00];
    assert_eq!(
        session
            .decode(VERSION_V2, CODEC_ZSTD1, &reserved, 1)
            .unwrap_err()
            .kind(),
        ErrorKind::DecompressFailed
    );

    // A 1025-byte input yields an odd-length zstd frame; transform codes must
    // reject the misaligned decoded length.
    let odd = text_bytes(1025);
    let (code, body) = session.encode(VERSION_V1, &odd, None).unwrap();
    assert_eq!(code, CODEC_ZSTD1);
    for transform in [CODEC_DELTA_U32_ZSTD1, CODEC_SHUFFLE16_ZSTD1] {
        assert_eq!(
            session
                .decode(VERSION_V2, transform, &body, odd.len())
                .unwrap_err()
                .kind(),
            ErrorKind::InvalidTransform
        );
    }
}

#[test]
fn old_versions_remain_usable_after_profile_updates() {
    let session = CompactSession::new(false, true);
    let input = text_bytes(4096);
    for version in [VERSION_V1, VERSION_V2, VERSION_V3] {
        roundtrip(&session, version, &input, Some(1.0));
    }
    session.set_cache_enabled(true);
    session.set_compression_enabled(false);
    for version in [VERSION_V1, VERSION_V2, VERSION_V3] {
        roundtrip(&session, version, &input, Some(1.0));
    }
    session.set_compression_enabled(true);
    for version in [VERSION_V1, VERSION_V2, VERSION_V3] {
        roundtrip(&session, version, &input, None);
    }
}

#[test]
fn concurrent_pool_and_profile_updates() {
    let session = Arc::new(CompactSession::new(false, true));
    let stop = Arc::new(AtomicBool::new(false));
    let toggle = {
        let session = Arc::clone(&session);
        let stop = Arc::clone(&stop);
        thread::spawn(move || {
            let mut cache = false;
            let mut compress = true;
            while !stop.load(Ordering::Relaxed) {
                session.set_cache_enabled(cache);
                session.set_compression_enabled(compress);
                let versions = session.advertised_versions();
                assert_eq!(versions.first(), Some(&VERSION_RAW));
                cache = !cache;
                compress = !compress;
                thread::yield_now();
            }
        })
    };

    let inputs = vec![
        counter_bytes(4096),
        audio_ramp(4096),
        text_bytes(8192),
        xorshift_bytes(4096, 0x7777),
    ];
    let errors = Arc::new(std::sync::Mutex::new(Vec::new()));
    let mut workers = Vec::new();
    for worker in 0..8usize {
        let session = Arc::clone(&session);
        let inputs = inputs.clone();
        let errors = Arc::clone(&errors);
        workers.push(thread::spawn(move || {
            for round in 0..25 {
                let input = &inputs[(worker + round) % inputs.len()];
                for version in [VERSION_V1, VERSION_V2, VERSION_V3] {
                    let result = (|| -> compact::Result<()> {
                        let (code, body) =
                            session.encode(version, input, Some(0.0))?;
                        let decoded =
                            session.decode(version, code, &body, input.len())?;
                        if decoded != *input {
                            return Err(CompactError::new(
                                ErrorKind::LengthMismatch,
                                "concurrent roundtrip mismatch",
                            ));
                        }
                        Ok(())
                    })();
                    if let Err(err) = result {
                        errors.lock().unwrap().push(err.to_string());
                    }
                }
            }
        }));
    }
    for worker in workers {
        worker.join().unwrap();
    }
    stop.store(true, Ordering::Relaxed);
    toggle.join().unwrap();
    let errors = errors.lock().unwrap();
    assert!(errors.is_empty(), "concurrent errors: {errors:?}");

    // Pool contexts survive profile updates and remain usable.
    let input = counter_bytes(4096);
    for _ in 0..16 {
        roundtrip(&session, VERSION_V2, &input, None);
    }
}
