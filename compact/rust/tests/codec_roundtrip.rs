use compact::codec::{Codec, CodecContext};
use compact::error::CompactError;
use compact::policy::{PayloadClass, Profile, classify, select, select_for};
use compact::wire::{
    CHUNKED_FLATE_VERSION, CODEC_CHUNKED_FLATE, MAX_RAW_BYTES, meets_savings_floor, minimum_savings,
};

fn xorshift_bytes(len: usize, mut state: u64) -> Vec<u8> {
    let mut output = Vec::with_capacity(len);
    while output.len() < len {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        output.extend_from_slice(&state.to_le_bytes());
    }
    output.truncate(len);
    output
}

fn text_bytes(len: usize) -> Vec<u8> {
    let line = b"2026-10-24T12:00:00Z storer read_at offset=0x00000000 len=32768 status=ok\n";
    let mut output = Vec::with_capacity(len);
    while output.len() < len {
        output.extend_from_slice(line);
    }
    output.truncate(len);
    output
}

fn counter_bytes(len: usize) -> Vec<u8> {
    let mut output = Vec::with_capacity(len);
    let mut value = 0u32;
    while output.len() < len {
        output.extend_from_slice(&value.to_le_bytes());
        value = value.wrapping_add(1);
    }
    output.truncate(len);
    output
}

#[test]
fn raw_roundtrip_and_length_checks() {
    let mut context = CodecContext::new().unwrap();
    let data = text_bytes(4096);
    let encoded = context.encode(Codec::Raw, &data).unwrap();
    assert_eq!(encoded.code, 0);
    assert_eq!(encoded.body, data);
    assert_eq!(context.decode(0, &encoded.body, data.len()).unwrap(), data);

    assert_eq!(
        context.decode(0, &data[..10], data.len()).unwrap_err(),
        CompactError::LengthMismatch {
            expected: data.len(),
            actual: 10
        }
    );
    assert_eq!(
        context.decode(0, &data, 0).unwrap_err(),
        CompactError::InvalidExpectedLength { len: 0 }
    );
}

#[test]
fn zstd_roundtrip_for_every_level() {
    let mut context = CodecContext::new().unwrap();
    let data = text_bytes(32 * 1024);
    for codec in [Codec::Zstd1, Codec::Zstd3, Codec::ZstdHigh] {
        let encoded = context.encode(codec, &data).unwrap();
        assert_eq!(encoded.code, codec.code());
        let decoded = context
            .decode(encoded.code, &encoded.body, data.len())
            .unwrap();
        assert_eq!(decoded, data);
    }
}

#[test]
fn solid_byte_roundtrip() {
    let mut context = CodecContext::new().unwrap();
    let data = vec![0xA5; 64 * 1024];
    let encoded = context.encode(Codec::SolidByte, &data).unwrap();
    assert_eq!(encoded.code, 255);
    assert_eq!(encoded.body, vec![0xA5]);
    assert_eq!(
        context.decode(255, &encoded.body, data.len()).unwrap(),
        data
    );

    assert_eq!(
        context.encode(Codec::SolidByte, b"abc").unwrap_err(),
        CompactError::NotSolidByte
    );
    assert_eq!(
        context.decode(255, &[1, 2], 4).unwrap_err(),
        CompactError::TruncatedBody { need: 1, actual: 2 }
    );
}

#[test]
fn chunked_flate_roundtrip_handles_partial_last_chunk() {
    let mut context = CodecContext::new().unwrap();
    for chunk_size in [4 * 1024, 8 * 1024] {
        for len in [1, 1023, 4096, 4097, 8191, 8192, 8193, 61440, 65536] {
            let data = text_bytes(len);
            let encoded = context.encode_chunked(&data, chunk_size).unwrap();
            assert_eq!(encoded.code, CODEC_CHUNKED_FLATE);
            assert_eq!(encoded.body[0], CHUNKED_FLATE_VERSION);
            let decoded = context
                .decode(CODEC_CHUNKED_FLATE, &encoded.body, data.len())
                .unwrap();
            assert_eq!(decoded, data, "len={len} chunk={chunk_size}");
        }
    }
}

#[test]
fn chunked_flate_default_roundtrip() {
    let mut context = CodecContext::new().unwrap();
    let data = counter_bytes(64 * 1024);
    let encoded = context.encode(Codec::ChunkedFlate, &data).unwrap();
    let decoded = context
        .decode(CODEC_CHUNKED_FLATE, &encoded.body, data.len())
        .unwrap();
    assert_eq!(decoded, data);
}

#[test]
fn encode_rejects_oversized_raw_input() {
    let mut context = CodecContext::new().unwrap();
    let data = vec![0u8; MAX_RAW_BYTES + 1];
    assert_eq!(
        context.encode(Codec::Raw, &data).unwrap_err(),
        CompactError::RawTooLarge {
            len: MAX_RAW_BYTES + 1
        }
    );
}

#[test]
fn fallback_returns_raw_when_compression_does_not_pay() {
    let mut context = CodecContext::new().unwrap();
    let data = xorshift_bytes(4096, 0x1234_5678_9abc_def0);
    let encoded = context.encode_with_fallback(Codec::Zstd3, &data).unwrap();
    assert_eq!(encoded.code, 0);
    assert_eq!(encoded.body, data);
}

#[test]
fn compression_floor_matches_protocol_rule() {
    assert_eq!(minimum_savings(100), 64);
    assert_eq!(minimum_savings(4096), 205);
    assert!(meets_savings_floor(4096, 3888));
    assert!(!meets_savings_floor(4096, 3900));
}

#[test]
fn truncated_and_malformed_chunked_bodies_are_rejected() {
    let mut context = CodecContext::new().unwrap();
    let data = text_bytes(8192);
    let encoded = context.encode_chunked(&data, 8192).unwrap();
    let body = encoded.body;

    assert!(matches!(
        context.decode(CODEC_CHUNKED_FLATE, &body[..3], data.len()),
        Err(CompactError::TruncatedBody { .. })
    ));

    let mut wrong_version = body.clone();
    wrong_version[0] = 9;
    assert_eq!(
        context
            .decode(CODEC_CHUNKED_FLATE, &wrong_version, data.len())
            .unwrap_err(),
        CompactError::UnsupportedChunkedVersion(9)
    );

    let mut wrong_chunk_size = body.clone();
    wrong_chunk_size[1..3].copy_from_slice(&1234u16.to_le_bytes());
    assert_eq!(
        context
            .decode(CODEC_CHUNKED_FLATE, &wrong_chunk_size, data.len())
            .unwrap_err(),
        CompactError::InvalidChunkSize(1234)
    );

    let mut wrong_count = body.clone();
    wrong_count[3..5].copy_from_slice(&7u16.to_le_bytes());
    assert!(matches!(
        context.decode(CODEC_CHUNKED_FLATE, &wrong_count, data.len()),
        Err(CompactError::InvalidChunkCount { .. })
    ));

    let mut bad_flags = body.clone();
    bad_flags[7] = 0x80;
    assert_eq!(
        context
            .decode(CODEC_CHUNKED_FLATE, &bad_flags, data.len())
            .unwrap_err(),
        CompactError::InvalidChunkFlags(0x80)
    );

    let mut trailing = body.clone();
    trailing.push(0);
    assert!(matches!(
        context.decode(CODEC_CHUNKED_FLATE, &trailing, data.len()),
        Err(CompactError::TrailingBytes { .. })
    ));
}

#[test]
fn malformed_zstd_and_unknown_codes_are_rejected() {
    let mut context = CodecContext::new().unwrap();
    assert_eq!(
        context.decode(1, &[1, 2, 3], 10).unwrap_err(),
        CompactError::DecompressFailed
    );
    assert_eq!(
        context.decode(200, &[], 10).unwrap_err(),
        CompactError::UnknownCodec(200)
    );
    assert!(matches!(
        context.decode(1, &[], 10),
        Err(CompactError::DecompressFailed)
    ));
}

#[test]
fn classifier_matches_payload_shapes() {
    assert_eq!(classify(&[]), PayloadClass::Empty);
    assert_eq!(classify(&vec![7u8; 8192]), PayloadClass::SolidByte);
    assert_eq!(
        classify(&xorshift_bytes(8192, 0xfeed_face_cafe_beef)),
        PayloadClass::Incompressible
    );
    assert_eq!(classify(&text_bytes(8192)), PayloadClass::TextLike);
    assert_eq!(classify(&counter_bytes(8192)), PayloadClass::Structured);

    let mut sparse = vec![0u8; 8192];
    sparse[100] = 1;
    assert_eq!(classify(&sparse), PayloadClass::Sparse);
}

#[test]
fn policy_bands_are_stable() {
    assert_eq!(
        select(PayloadClass::Empty, 0, Profile::Balanced),
        Codec::Raw
    );
    assert_eq!(
        select(PayloadClass::SolidByte, 4096, Profile::Balanced),
        Codec::SolidByte
    );
    assert_eq!(
        select(PayloadClass::Incompressible, 4096, Profile::Network),
        Codec::Raw
    );
    assert_eq!(
        select(PayloadClass::TextLike, 512, Profile::Balanced),
        Codec::Raw
    );
    assert_eq!(
        select(PayloadClass::TextLike, 2048, Profile::Balanced),
        Codec::Zstd1
    );
    assert_eq!(
        select(PayloadClass::TextLike, 8192, Profile::Balanced),
        Codec::Zstd3
    );
    assert_eq!(
        select(PayloadClass::TextLike, 32 * 1024, Profile::Balanced),
        Codec::Zstd3
    );
    assert_eq!(
        select(PayloadClass::TextLike, 8192, Profile::Network),
        Codec::Zstd3
    );
    assert_eq!(
        select(PayloadClass::Sparse, 4096, Profile::Balanced),
        Codec::ZstdHigh
    );
    assert_eq!(
        select(PayloadClass::Structured, 32 * 1024, Profile::Balanced),
        Codec::Zstd3
    );
    assert_eq!(
        select(PayloadClass::Structured, 32 * 1024, Profile::Network),
        Codec::ZstdHigh
    );
    assert_eq!(
        select(PayloadClass::TextLike, 8192, Profile::Cpu),
        Codec::Zstd1
    );
    assert_eq!(
        select_for(&text_bytes(4096), Profile::Balanced),
        Codec::Zstd3
    );
}

#[test]
fn selected_policy_roundtrips_every_profile() {
    let cases = [
        text_bytes(512),
        text_bytes(4096),
        text_bytes(32 * 1024),
        counter_bytes(16 * 1024),
        vec![0u8; 16 * 1024],
        xorshift_bytes(8192, 0x0bad_f00d_dead_beef),
    ];
    let mut context = CodecContext::new().unwrap();
    for profile in Profile::ALL {
        for data in &cases {
            let codec = select_for(data, profile);
            let encoded = context.encode_with_fallback(codec, data).unwrap();
            let decoded = context
                .decode(encoded.code, &encoded.body, data.len())
                .unwrap();
            assert_eq!(&decoded, data, "profile={profile:?} codec={codec:?}");
        }
    }
}
