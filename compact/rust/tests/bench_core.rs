#![cfg(feature = "bench")]

use std::sync::Arc;
use std::sync::atomic::{AtomicBool, Ordering};
use std::thread;

use compact::bench::tools::{decode_code, encode_code, encode_code_with_fallback};
use compact::bench::{
    FeatureClass, PayloadClass, Profile, RegionPolicy, analyze, classify, classify_feature,
    codec_allowed, codec_label, decode_native, delta_u32, encode_native, highest_common,
    is_solid_byte, is_supported_version, looks_like_table, meets_savings_floor, minimum_savings,
    select, shuffle16, undelta_u32, unshuffle16, validate_native_input, validate_versions,
};
use compact::{
    CODEC_DELTA_U32_ZSTD1, CODEC_RAW, CODEC_SHUFFLE16_ZSTD1, CODEC_SOLID_BYTE, CODEC_ZSTD1,
    CODEC_ZSTD3, CODEC_ZSTD_HIGH, CompactError, CompactSession, ErrorKind, MAX_RAW_BYTES,
    VERSION_RAW, VERSION_V1, VERSION_V2, VERSION_V3,
};

fn assert_send_sync<T: Send + Sync>() {}

#[test]
fn session_is_send_and_sync() {
    assert_send_sync::<CompactSession>();
}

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

#[test]
fn constants_and_labels() {
    assert_eq!(codec_label(CODEC_RAW), "raw");
    assert_eq!(codec_label(CODEC_ZSTD1), "zstd-1");
    assert_eq!(codec_label(CODEC_ZSTD3), "zstd-3");
    assert_eq!(codec_label(CODEC_ZSTD_HIGH), "zstd-high");
    assert_eq!(codec_label(CODEC_DELTA_U32_ZSTD1), "delta-u32+zstd-1");
    assert_eq!(codec_label(CODEC_SHUFFLE16_ZSTD1), "shuffle16+zstd-1");
    assert_eq!(codec_label(CODEC_SOLID_BYTE), "solid-byte");
    assert_eq!(codec_label(4), "");
    assert_eq!(MAX_RAW_BYTES, 65_536);
    assert_eq!(minimum_savings(100), 64);
    assert_eq!(minimum_savings(4096), 205);
    assert!(meets_savings_floor(4096, 3888));
    assert!(!meets_savings_floor(4096, 3900));
}

#[test]
fn version_set_validation_and_negotiation() {
    assert!(validate_versions(&[0]));
    assert!(validate_versions(&[0, 1, 2, 3]));
    assert!(!validate_versions(&[]));
    assert!(!validate_versions(&[1]));
    assert!(!validate_versions(&[0, 0]));
    assert!(!validate_versions(&[0, 2, 1]));
    let too_many: Vec<u16> = (0..=64).collect();
    assert!(!validate_versions(&too_many));
    assert_eq!(highest_common(&[0, 1, 2, 3], &[0, 2, 3, 4]), Some(3));
    assert_eq!(highest_common(&[0, 1], &[0, 2]), None);
    assert_eq!(highest_common(&[0], &[0]), None);
    assert_eq!(highest_common(&[0, 1, 2], &[0]), None);
    assert_eq!(highest_common(&[0], &[0, 2, 3, 4]), None);
    assert!(is_supported_version(VERSION_V1));
    assert!(is_supported_version(VERSION_V2));
    assert!(is_supported_version(VERSION_V3));
    assert!(!is_supported_version(VERSION_RAW));
    assert!(!is_supported_version(4));
    assert!(!codec_allowed(VERSION_V1, CODEC_ZSTD_HIGH));
    assert!(!codec_allowed(VERSION_V1, CODEC_DELTA_U32_ZSTD1));
    assert!(!codec_allowed(VERSION_V1, CODEC_SHUFFLE16_ZSTD1));
    assert!(codec_allowed(VERSION_V2, CODEC_ZSTD_HIGH));
    assert!(codec_allowed(VERSION_V3, CODEC_DELTA_U32_ZSTD1));
    assert!(!codec_allowed(VERSION_V3, 4));
}

#[test]
fn native_version_zero_raw_solid_bounds() {
    assert!(!is_solid_byte(&[]));
    assert!(is_solid_byte(&[7]));
    assert!(is_solid_byte(&[7, 7, 7]));
    assert!(!is_solid_byte(&[7, 8]));

    assert_eq!(encode_native(&[]).unwrap(), (CODEC_RAW, vec![]));
    assert_eq!(
        encode_native(&[9, 9, 9]).unwrap(),
        (CODEC_SOLID_BYTE, vec![9])
    );
    assert_eq!(encode_native(&[1, 2]).unwrap(), (CODEC_RAW, vec![1, 2]));

    let decoded = decode_native(CODEC_SOLID_BYTE, &[9], 4).unwrap();
    assert_eq!(decoded, vec![9, 9, 9, 9]);
    assert_eq!(
        decode_native(CODEC_RAW, &[1, 2], 2).unwrap(),
        vec![1, 2]
    );

    let too_large = vec![0x11; MAX_RAW_BYTES + 1];
    assert_eq!(
        encode_native(&too_large).unwrap_err().kind(),
        ErrorKind::RawTooLarge
    );
    assert_eq!(validate_native_input(&too_large).unwrap_err().kind(), ErrorKind::RawTooLarge);
    assert_eq!(
        decode_native(CODEC_RAW, &[1], 0).unwrap_err().kind(),
        ErrorKind::InvalidExpectedLength
    );
    assert_eq!(
        decode_native(CODEC_ZSTD1, &[1], 1).unwrap_err().kind(),
        ErrorKind::UnknownCodec
    );
    assert_eq!(
        decode_native(CODEC_RAW, &[1, 2], 1).unwrap_err().kind(),
        ErrorKind::LengthMismatch
    );
    assert_eq!(
        decode_native(CODEC_SOLID_BYTE, &[], 4).unwrap_err().kind(),
        ErrorKind::TruncatedBody
    );
}

#[test]
fn transforms_roundtrip_and_reject_alignment() {
    for input in [
        counter_bytes(4096),
        xorshift_bytes(4096, 0x1234),
        Vec::new(),
    ] {
        let encoded = delta_u32(&input).unwrap();
        assert_eq!(undelta_u32(&encoded).unwrap(), input);
    }
    for input in [audio_ramp(4096), xorshift_bytes(4096, 99), Vec::new()] {
        let encoded = shuffle16(&input).unwrap();
        assert_eq!(unshuffle16(&encoded).unwrap(), input);
    }
    assert_eq!(
        delta_u32(&[1, 2, 3]).unwrap_err().kind(),
        ErrorKind::InvalidTransform
    );
    assert_eq!(
        shuffle16(&[1]).unwrap_err().kind(),
        ErrorKind::InvalidTransform
    );
    assert_eq!(
        delta_u32(&[1; 4]).unwrap().len(),
        4
    );
}

#[test]
fn direct_codec_roundtrips_and_rejects_reserved_code() {
    let inputs: Vec<Vec<u8>> = vec![
        vec![0u8; 4096],
        text_bytes(4096),
        counter_bytes(4096),
        audio_ramp(4096),
    ];
    let session = CompactSession::new(true, true);
    for code in [
        CODEC_RAW,
        CODEC_ZSTD1,
        CODEC_ZSTD3,
        CODEC_ZSTD_HIGH,
        CODEC_DELTA_U32_ZSTD1,
        CODEC_SHUFFLE16_ZSTD1,
        CODEC_SOLID_BYTE,
    ] {
        for input in &inputs {
            let body = match encode_code(&session, code, input) {
                Ok(body) => body,
                Err(err) if matches!(code, CODEC_DELTA_U32_ZSTD1 | CODEC_SHUFFLE16_ZSTD1)
                    && err.kind() == ErrorKind::InvalidTransform =>
                {
                    continue;
                }
                Err(err) if code == CODEC_SOLID_BYTE
                    && !is_solid_byte(input)
                    && err.kind() == ErrorKind::NotSolidByte =>
                {
                    continue;
                }
                Err(err) => panic!("encode code {code}: {err}"),
            };
            if code == CODEC_SOLID_BYTE && !is_solid_byte(input) {
                panic!("solid encode should have failed");
            }
            let decoded = decode_code(&session, code, &body, input.len()).unwrap();
            assert_eq!(&decoded, input, "code {code}");
        }
    }
    assert_eq!(
        encode_code(&CompactSession::new(true, true), 4, &[1, 2, 3]).unwrap_err().kind(),
        ErrorKind::UnknownCodec
    );
    assert_eq!(
        decode_code(&CompactSession::new(true, true), 4, &[1, 2, 3], 3).unwrap_err().kind(),
        ErrorKind::UnknownCodec
    );
    assert_eq!(
        encode_code(&CompactSession::new(true, true), CODEC_SOLID_BYTE, &[]).unwrap_err().kind(),
        ErrorKind::EmptyInput
    );
    assert_eq!(
        encode_code(&CompactSession::new(true, true), CODEC_SOLID_BYTE, &[1, 2])
            .unwrap_err()
            .kind(),
        ErrorKind::NotSolidByte
    );
    assert_eq!(
        encode_code(&CompactSession::new(true, true), CODEC_DELTA_U32_ZSTD1, &[1, 2, 3])
            .unwrap_err()
            .kind(),
        ErrorKind::InvalidTransform
    );
    assert_eq!(
        encode_code(&CompactSession::new(true, true), CODEC_SHUFFLE16_ZSTD1, &[1])
            .unwrap_err()
            .kind(),
        ErrorKind::InvalidTransform
    );
}

#[test]
fn bench_decode_code_shares_version_code_constraint_with_v3_decode() {
    let session = CompactSession::new(true, true);
    let body = [7u8];
    for code in 0..=u8::MAX {
        let bench = decode_code(&session, code, &body, 4).map_err(|err| err.kind());
        let versioned = session
            .decode(VERSION_V3, code, &body, 4)
            .map_err(|err| err.kind());
        assert_eq!(bench, versioned, "code {code}");
    }
    assert_eq!(
        decode_code(&session, 4, &body, 4).unwrap_err().kind(),
        ErrorKind::UnknownCodec
    );
}

#[test]
fn savings_fallback_returns_raw_for_incompressible_data() {
    let session = CompactSession::new(true, true);
    let random = xorshift_bytes(4096, 0x5eed5eed);
    for code in [CODEC_ZSTD1, CODEC_ZSTD3, CODEC_ZSTD_HIGH, CODEC_DELTA_U32_ZSTD1, CODEC_SHUFFLE16_ZSTD1] {
        let body = encode_code_with_fallback(&session, code, &random).unwrap();
        assert_eq!(body, random, "code {code} should fall back to raw");
    }
    let zeros = vec![0u8; 4096];
    for code in [CODEC_ZSTD1, CODEC_ZSTD3, CODEC_ZSTD_HIGH] {
        let body = encode_code_with_fallback(&session, code, &zeros).unwrap();
        assert!(body.len() < zeros.len());
    }
}

#[test]
fn sixty_four_kib_boundaries_and_empty_input() {
    let session = CompactSession::new(true, true);
    let empty: Vec<u8> = Vec::new();
    for version in [VERSION_V1, VERSION_V2, VERSION_V3] {
        assert_eq!(session.encode(version, &empty, None).unwrap(), (CODEC_RAW, vec![]));
        assert_eq!(
            session
                .decode(version, CODEC_RAW, &[], 0)
                .unwrap_err()
                .kind(),
            ErrorKind::InvalidExpectedLength
        );
    }
    let max_raw = vec![0x55u8; MAX_RAW_BYTES];
    let (code, body) = session.encode(VERSION_V1, &max_raw, None).unwrap();
    assert_eq!(code, CODEC_SOLID_BYTE);
    assert_eq!(session.decode(VERSION_V1, code, &body, MAX_RAW_BYTES).unwrap(), max_raw);

    let max_text = text_bytes(MAX_RAW_BYTES);
    let (code, body) = session.encode(VERSION_V1, &max_text, None).unwrap();
    assert_eq!(
        session.decode(VERSION_V1, code, &body, MAX_RAW_BYTES).unwrap(),
        max_text
    );

    let too_large = vec![1u8; MAX_RAW_BYTES + 1];
    for version in [VERSION_V1, VERSION_V2, VERSION_V3] {
        assert_eq!(
            session.encode(version, &too_large, None).unwrap_err().kind(),
            ErrorKind::RawTooLarge
        );
    }
    let solid_too_large = vec![7u8; MAX_RAW_BYTES + 1];
    assert_eq!(
        session
            .encode(VERSION_V2, &solid_too_large, None)
            .unwrap_err()
            .kind(),
        ErrorKind::RawTooLarge
    );
    assert_eq!(
        encode_code(&CompactSession::new(true, true), CODEC_ZSTD1, &too_large).unwrap_err().kind(),
        ErrorKind::RawTooLarge
    );
    assert_eq!(
        session
            .decode(VERSION_V2, CODEC_RAW, &too_large, 1024)
            .unwrap_err()
            .kind(),
        ErrorKind::BodyTooLarge
    );
    assert_eq!(
        session
            .decode(VERSION_V2, CODEC_RAW, &[1], MAX_RAW_BYTES + 1)
            .unwrap_err()
            .kind(),
        ErrorKind::InvalidExpectedLength
    );

    // A 64 KiB incompressible payload must either fit or fall back to raw.
    let random = xorshift_bytes(MAX_RAW_BYTES, 0xcafe_babe);
    let body = encode_code_with_fallback(&session, CODEC_ZSTD1, &random).unwrap();
    assert_eq!(body.len(), MAX_RAW_BYTES);
    assert_eq!(body, random);
}

#[test]
fn version_selection_and_code_isolation() {
    let session = CompactSession::new(false, true);
    let small_text = text_bytes(2048);
    assert_eq!(session.encode(VERSION_V1, &small_text, None).unwrap().0, CODEC_ZSTD1);
    let large_text = text_bytes(8192);
    assert_eq!(session.encode(VERSION_V1, &large_text, None).unwrap().0, CODEC_ZSTD3);
    assert_eq!(
        session.encode(VERSION_V1, &text_bytes(512), None).unwrap().0,
        CODEC_RAW
    );
    let random = xorshift_bytes(8192, 0xabcdef);
    assert_eq!(session.encode(VERSION_V1, &random, None).unwrap().0, CODEC_RAW);

    // Version 1 rejects codes introduced for versions 2/3.
    let zstd_high = encode_code(&session, CODEC_ZSTD_HIGH, &text_bytes(4096)).unwrap();
    assert_eq!(
        session
            .decode(VERSION_V1, CODEC_ZSTD_HIGH, &zstd_high, 4096)
            .unwrap_err()
            .kind(),
        ErrorKind::UnknownCodec
    );
    assert!(session
        .decode(VERSION_V2, CODEC_ZSTD_HIGH, &zstd_high, 4096)
        .is_ok());

    let counter = counter_bytes(4096);
    let (code, body) = session.encode(VERSION_V2, &counter, Some(0.0)).unwrap();
    assert_eq!(code, CODEC_DELTA_U32_ZSTD1);
    assert_eq!(
        session.decode(VERSION_V2, code, &body, counter.len()).unwrap(),
        counter
    );
    // v2 4 KiB high-bandwidth raw escape, v3 does not escape.
    let (v2_high, v2_body) = session.encode(VERSION_V2, &counter, Some(1.0)).unwrap();
    assert_eq!(v2_high, CODEC_RAW);
    assert_eq!(v2_body, counter);
    let (v3_high, v3_body) = session.encode(VERSION_V3, &counter, Some(1.0)).unwrap();
    assert_ne!(v3_high, CODEC_RAW);
    assert_eq!(
        session.decode(VERSION_V3, v3_high, &v3_body, counter.len()).unwrap(),
        counter
    );

    let counter_60k = counter_bytes(61440);
    let (code, _) = session.encode(VERSION_V2, &counter_60k, Some(1.0)).unwrap();
    assert_eq!(code, CODEC_DELTA_U32_ZSTD1);

    let audio = audio_ramp(4096);
    let (v2_audio, _) = session.encode(VERSION_V2, &audio, Some(0.0)).unwrap();
    assert_eq!(v2_audio, CODEC_SHUFFLE16_ZSTD1);
    let (v2_audio_high, _) = session.encode(VERSION_V2, &audio, Some(1.0)).unwrap();
    assert_eq!(v2_audio_high, CODEC_RAW);
    let (v3_audio_high, v3_audio_body) = session.encode(VERSION_V3, &audio, Some(1.0)).unwrap();
    assert_eq!(v3_audio_high, CODEC_SHUFFLE16_ZSTD1);
    assert_eq!(
        session
            .decode(VERSION_V3, v3_audio_high, &v3_audio_body, audio.len())
            .unwrap(),
        audio
    );

    let incompressible = xorshift_bytes(32768, 0xfeedface);
    assert_eq!(
        session.encode(VERSION_V2, &incompressible, None).unwrap().0,
        CODEC_RAW
    );
    let solid = vec![0x33u8; 4096];
    assert_eq!(
        session.encode(VERSION_V2, &solid, None).unwrap(),
        (CODEC_SOLID_BYTE, vec![0x33])
    );
    let empty: Vec<u8> = Vec::new();
    assert_eq!(
        session.encode(VERSION_V2, &empty, None).unwrap(),
        (CODEC_RAW, vec![])
    );

    for version in [VERSION_V1, VERSION_V2, VERSION_V3] {
        assert_eq!(
            session
                .decode(version, 4, &[1, 2, 3], 4096)
                .unwrap_err()
                .kind(),
            ErrorKind::UnknownCodec
        );
    }
    assert_eq!(
        session
            .encode(VERSION_RAW, &small_text, None)
            .unwrap_err()
            .kind(),
        ErrorKind::UnsupportedVersion
    );
    assert_eq!(
        session
            .decode(4, CODEC_RAW, &[1], 1)
            .unwrap_err()
            .kind(),
        ErrorKind::UnsupportedVersion
    );
    assert_eq!(
        session.encode(4, &[1], None).unwrap_err().kind(),
        ErrorKind::UnsupportedVersion
    );
    assert_eq!(
        session.decode(VERSION_V2, CODEC_ZSTD1, &[], 1)
            .unwrap_err()
            .kind(),
        ErrorKind::DecompressFailed
    );
}

#[test]
fn zstd_malformed_categories() {
    let session = CompactSession::new(true, true);
    let zeros = vec![0u8; 4096];
    let valid = encode_code(&session, CODEC_ZSTD3, &zeros).unwrap();
    let expected = zeros.len();

    // Trailing byte and concatenated frame.
    let mut trailing = valid.clone();
    trailing.push(0);
    assert_eq!(
        session
            .decode(VERSION_V2, CODEC_ZSTD3, &trailing, expected)
            .unwrap_err()
            .kind(),
        ErrorKind::TrailingBytes
    );
    let mut concatenated = valid.clone();
    concatenated.extend_from_slice(&valid);
    assert_eq!(
        session
            .decode(VERSION_V2, CODEC_ZSTD3, &concatenated, expected)
            .unwrap_err()
            .kind(),
        ErrorKind::TrailingBytes
    );

    // Truncated frame and empty body.
    assert_eq!(
        session
            .decode(VERSION_V2, CODEC_ZSTD3, &valid[..4], expected)
            .unwrap_err()
            .kind(),
        ErrorKind::DecompressFailed
    );
    assert_eq!(
        session
            .decode(VERSION_V2, CODEC_ZSTD3, &[], expected)
            .unwrap_err()
            .kind(),
        ErrorKind::DecompressFailed
    );

    // Output larger than expected_len.
    let err = session
        .decode(VERSION_V2, CODEC_ZSTD3, &valid, 100)
        .unwrap_err();
    assert!(
        matches!(err.kind(), ErrorKind::OutputTooLarge | ErrorKind::DecompressFailed),
        "unexpected kind {:?}: {err}",
        err.kind()
    );

    // Output smaller than expected_len.
    assert_eq!(
        session
            .decode(VERSION_V2, CODEC_ZSTD3, &valid, expected + 1)
            .unwrap_err()
            .kind(),
        ErrorKind::LengthMismatch
    );

    // Window descriptor larger than the 64 KiB protocol cap (including a
    // 64 KiB base with a non-zero mantissa).
    let big_window = vec![0x28, 0xB5, 0x2F, 0xFD, 0x00, 0x38, 0x01, 0x00, 0x00];
    assert_eq!(
        session
            .decode(VERSION_V2, CODEC_ZSTD1, &big_window, 1)
            .unwrap_err()
            .kind(),
        ErrorKind::DecompressFailed
    );
    let mantissa_window = vec![0x28, 0xB5, 0x2F, 0xFD, 0x00, 0x31, 0x01, 0x00, 0x00];
    assert_eq!(
        session
            .decode(VERSION_V2, CODEC_ZSTD1, &mantissa_window, 1)
            .unwrap_err()
            .kind(),
        ErrorKind::DecompressFailed
    );
    // Reserved frame descriptor bit.
    let reserved = [0x28, 0xB5, 0x2F, 0xFD, 0x68, 0x00, 0x00, 0x00, 0x00];
    assert_eq!(
        session
            .decode(VERSION_V2, CODEC_ZSTD1, &reserved, 1)
            .unwrap_err()
            .kind(),
        ErrorKind::DecompressFailed
    );

    // Transform code with misaligned expected length.
    let three = encode_code(&session, CODEC_ZSTD1, &[1, 2, 3]).unwrap();
    assert_eq!(
        session
            .decode(VERSION_V2, CODEC_DELTA_U32_ZSTD1, &three, 3)
            .unwrap_err()
            .kind(),
        ErrorKind::InvalidTransform
    );
    assert_eq!(
        session
            .decode(VERSION_V2, CODEC_SHUFFLE16_ZSTD1, &three, 3)
            .unwrap_err()
            .kind(),
        ErrorKind::InvalidTransform
    );

    // Raw/solid body size mismatches.
    assert_eq!(
        session
            .decode(VERSION_V2, CODEC_RAW, &[1, 2, 3], 8)
            .unwrap_err()
            .kind(),
        ErrorKind::LengthMismatch
    );
    assert_eq!(
        session
            .decode(VERSION_V2, CODEC_SOLID_BYTE, &[1, 2], 8)
            .unwrap_err()
            .kind(),
        ErrorKind::TruncatedBody
    );
}

fn assert_output_too_large_error(err: &CompactError) {
    assert!(matches!(err.kind(), ErrorKind::OutputTooLarge));
}

#[test]
fn zstd_output_cap_is_output_too_large() {
    let session = CompactSession::new(true, true);
    let zeros = vec![0u8; 4096];
    let body = encode_code(&session, CODEC_ZSTD3, &zeros).unwrap();
    let err = session.decode(VERSION_V2, CODEC_ZSTD3, &body, 100).unwrap_err();
    assert_output_too_large_error(&err);
}

#[test]
fn session_advertised_versions_and_updates() {
    let session = CompactSession::new(false, false);
    assert!(!session.cache_enabled());
    assert!(!session.compression_enabled());
    assert_eq!(session.advertised_versions(), vec![0]);

    session.set_cache_enabled(true);
    assert_eq!(session.advertised_versions(), vec![0]);

    session.set_compression_enabled(true);
    assert_eq!(session.advertised_versions(), vec![0, 1, 2, 3]);

    session.set_cache_enabled(false);
    assert_eq!(session.advertised_versions(), vec![0, 1, 2]);

    session.set_cache_enabled(true);
    session.set_compression_enabled(true);
    assert_eq!(session.advertised_versions(), vec![0, 1, 2, 3]);

    session.set_cache_enabled(false);
    session.set_compression_enabled(true);
    assert_eq!(session.advertised_versions(), vec![0, 1, 2]);

    session.set_compression_enabled(false);
    assert_eq!(session.advertised_versions(), vec![0]);

    // Switching back to compression on with cache on advertises all versions.
    session.set_cache_enabled(true);
    session.set_compression_enabled(true);
    assert_eq!(session.advertised_versions(), vec![0, 1, 2, 3]);

    // Old versions keep working after profile updates.
    let input = text_bytes(4096);
    for version in [VERSION_V1, VERSION_V2, VERSION_V3] {
        let (code, body) = session.encode(version, &input, None).unwrap();
        assert_eq!(
            session.decode(version, code, &body, input.len()).unwrap(),
            input
        );
    }
    session.set_compression_enabled(false);
    session.set_cache_enabled(false);
    for version in [VERSION_V1, VERSION_V2, VERSION_V3] {
        let (code, body) = session.encode(version, &input, None).unwrap();
        assert_eq!(
            session.decode(version, code, &body, input.len()).unwrap(),
            input
        );
    }
}

#[test]
fn session_concurrent_pool_and_profile_updates() {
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
                assert!(versions.first() == Some(&VERSION_RAW));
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
                        let decoded = session.decode(version, code, &body, input.len())?;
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
        let (code, body) = session.encode(VERSION_V2, &input, None).unwrap();
        assert_eq!(
            session.decode(VERSION_V2, code, &body, input.len()).unwrap(),
            input
        );
    }
}

#[test]
fn classic_profile_selection_and_region_backoff() {
    assert_eq!(select(PayloadClass::Empty, 0, Profile::Balanced), CODEC_RAW);
    assert_eq!(
        select(PayloadClass::SolidByte, 4096, Profile::Balanced),
        CODEC_SOLID_BYTE
    );
    assert_eq!(
        select(PayloadClass::Incompressible, 4096, Profile::Network),
        CODEC_RAW
    );
    assert_eq!(select(PayloadClass::Text, 512, Profile::Balanced), CODEC_RAW);
    assert_eq!(
        select(PayloadClass::Text, 2048, Profile::Balanced),
        CODEC_ZSTD1
    );
    assert_eq!(
        select(PayloadClass::Text, 8192, Profile::Balanced),
        CODEC_ZSTD3
    );
    assert_eq!(
        select(PayloadClass::Text, 8192, Profile::Cpu),
        CODEC_ZSTD1
    );
    assert_eq!(
        select(PayloadClass::Sparse, 4096, Profile::Balanced),
        CODEC_ZSTD_HIGH
    );
    assert_eq!(
        select(PayloadClass::Structured, 32768, Profile::Network),
        CODEC_ZSTD_HIGH
    );
    assert_eq!(
        select(PayloadClass::Structured, 32768, Profile::Balanced),
        CODEC_ZSTD3
    );

    let noise = xorshift_bytes(4096, 0x99);
    assert!(!looks_like_table(&noise));
    assert!(looks_like_table(&counter_bytes(4096)));

    let mut policy = RegionPolicy::new();
    let mut calls = 0;
    let first = policy.select_with(0, &noise, Profile::Balanced, |code, _| {
        assert_eq!(code, CODEC_ZSTD1);
        calls += 1;
        noise.len()
    });
    assert_eq!(first, CODEC_RAW);
    assert_eq!(calls, 1);
    assert_eq!(policy.skip_left(0), 1);
    let skipped = policy.select_with(4096, &noise, Profile::Balanced, |_, _| {
        calls += 1;
        noise.len()
    });
    assert_eq!(skipped, CODEC_RAW);
    assert_eq!(calls, 1);
    assert_eq!(policy.skip_left(0), 0);
    let saved = policy.select_with(1 << 20, &noise, Profile::Balanced, |_, _| 100);
    assert_eq!(saved, CODEC_ZSTD1);
}

#[test]
fn classification_and_feature_buckets() {
    assert_eq!(classify(&[]), PayloadClass::Empty);
    assert_eq!(classify(&vec![7u8; 8192]), PayloadClass::SolidByte);
    assert_eq!(
        classify(&xorshift_bytes(8192, 0xfeedface_cafebeef)),
        PayloadClass::Incompressible
    );
    assert_eq!(classify(&text_bytes(8192)), PayloadClass::Text);
    assert_eq!(classify(&counter_bytes(8192)), PayloadClass::Structured);
    let mut sparse = vec![0u8; 8192];
    sparse[100] = 1;
    assert_eq!(classify(&sparse), PayloadClass::Sparse);

    let features = analyze(&xorshift_bytes(32768, 7));
    assert!(features.byte_entropy >= 7.5);
    assert!(features.delta_entropy >= 14.0);
    assert!(features.repeat_rate <= 0.02);
    assert!(features.table_score <= 0.02);
    let counter = analyze(&counter_bytes(32768));
    assert!(counter.table_score >= 0.95);
    assert!(matches!(
        classify_feature(counter),
        FeatureClass::TableHot | FeatureClass::TableCold
    ));
    assert_eq!(
        classify_feature(analyze(&audio_ramp(8192))),
        FeatureClass::AudioLow
    );
}
