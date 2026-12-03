use compact::codec::{Codec, CodecContext};
use compact::error::CompactError;
use compact::policy::{PayloadClass, Profile, classify, select, select_for};
use compact::wire::{MAX_RAW_BYTES, meets_savings_floor, minimum_savings};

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
