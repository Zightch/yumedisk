#![cfg(feature = "bench")]

use std::collections::BTreeMap;
use std::fs;
use std::path::PathBuf;

use base64::Engine;
use base64::engine::general_purpose::STANDARD as BASE64;
use compact::codec::CodecContext;
use compact::wire::{
    CODEC_DELTA_U32_ZSTD_1, CODEC_RAW, CODEC_SHUFFLE16_ZSTD_1, CODEC_SOLID_BYTE, CODEC_ZSTD_1,
    CODEC_ZSTD_3, CODEC_ZSTD_HIGH,
};
use compact::{CompactContext, VERSION_V2};
use serde::Deserialize;
use sha2::{Digest, Sha256};

#[derive(Deserialize)]
struct InputsFile {
    version: u32,
    inputs: Vec<InputEntry>,
}

#[derive(Deserialize)]
struct InputEntry {
    name: String,
    size: usize,
    data_b64: String,
    sha256: String,
}

#[derive(Deserialize)]
struct EncodingsFile {
    version: u32,
    encodings: Vec<EncodingEntry>,
}

#[derive(Deserialize)]
struct EncodingEntry {
    input: String,
    codec: String,
    code: u8,
    body_b64: String,
    plain_len: usize,
    plain_sha256: String,
}

#[derive(Deserialize)]
struct PolicyFile {
    version: u32,
    entries: Vec<PolicyEntry>,
}

#[derive(Deserialize)]
struct PolicyEntry {
    input: String,
    gbps: f64,
    code: u8,
}

fn vector_dir() -> PathBuf {
    PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../vectors/v2")
}

fn sha256_hex(bytes: &[u8]) -> String {
    Sha256::digest(bytes)
        .iter()
        .map(|byte| format!("{byte:02x}"))
        .collect()
}

fn load<T: for<'de> Deserialize<'de>>(name: &str) -> T {
    let path = vector_dir().join(name);
    let bytes = fs::read(&path).unwrap_or_else(|error| panic!("{}: {error}", path.display()));
    serde_json::from_slice(&bytes).unwrap_or_else(|error| panic!("{}: {error}", path.display()))
}

#[test]
fn inputs_are_well_formed() {
    let file: InputsFile = load("inputs.json");
    assert_eq!(file.version, 2);
    for input in &file.inputs {
        let data = BASE64.decode(&input.data_b64).expect("base64");
        assert_eq!(data.len(), input.size, "{}", input.name);
        assert_eq!(sha256_hex(&data), input.sha256, "{}", input.name);
    }
}

fn check_encoding_file(file_name: &str) {
    let inputs: InputsFile = load("inputs.json");
    let by_name: BTreeMap<&str, &InputEntry> = inputs
        .inputs
        .iter()
        .map(|input| (input.name.as_str(), input))
        .collect();
    let encodings: EncodingsFile = load(file_name);
    assert_eq!(encodings.version, 2);

    let mut context = CodecContext::new().unwrap();
    for encoding in &encodings.encodings {
        let input = by_name
            .get(encoding.input.as_str())
            .unwrap_or_else(|| panic!("unknown input {}", encoding.input));
        let body = BASE64.decode(&encoding.body_b64).expect("body base64");
        let decoded = context
            .decode(encoding.code, &body, encoding.plain_len)
            .unwrap_or_else(|error| {
                panic!("{} / {} failed: {error}", encoding.input, encoding.codec)
            });
        assert_eq!(decoded.len(), input.size);
        assert_eq!(sha256_hex(&decoded), encoding.plain_sha256);
    }
}

#[test]
fn every_rust_encoding_decodes_with_the_same_plaintext() {
    check_encoding_file("rust-encodings.json");
}

#[test]
fn every_go_encoding_decodes_with_the_same_plaintext() {
    check_encoding_file("go-encodings.json");
}

#[test]
fn v2_context_accepts_only_v2_codes() {
    let encodings: EncodingsFile = load("go-encodings.json");
    let mut context = CompactContext::for_version(VERSION_V2).unwrap();
    for encoding in &encodings.encodings {
        let body = BASE64.decode(&encoding.body_b64).expect("body base64");
        let allowed = matches!(
            encoding.code,
            CODEC_RAW
                | CODEC_ZSTD_1
                | CODEC_ZSTD_3
                | CODEC_ZSTD_HIGH
                | CODEC_DELTA_U32_ZSTD_1
                | CODEC_SHUFFLE16_ZSTD_1
                | CODEC_SOLID_BYTE
        );
        let decoded = context.decode(encoding.code, &body, encoding.plain_len);
        if !allowed {
            assert!(
                decoded.is_err(),
                "{}: code {} should be rejected by v2",
                encoding.codec,
                encoding.code
            );
            continue;
        }
        let decoded = decoded.unwrap_or_else(|error| panic!("{}: {error}", encoding.codec));
        assert_eq!(sha256_hex(&decoded), encoding.plain_sha256);
    }
}

#[test]
fn policy_matches_the_golden_codes() {
    let inputs: InputsFile = load("inputs.json");
    let by_name: BTreeMap<&str, &InputEntry> = inputs
        .inputs
        .iter()
        .map(|input| (input.name.as_str(), input))
        .collect();
    let policy: PolicyFile = load("policy.json");
    assert_eq!(policy.version, 2);
    for entry in &policy.entries {
        let input = by_name
            .get(entry.input.as_str())
            .unwrap_or_else(|| panic!("unknown input {}", entry.input));
        let data = BASE64.decode(&input.data_b64).expect("base64");
        let mut context = CompactContext::for_version(VERSION_V2).unwrap();
        let encoded = context
            .encode_with_bandwidth(&data, Some(entry.gbps))
            .unwrap_or_else(|error| panic!("{}: {error}", entry.input));
        assert_eq!(
            encoded.code, entry.code,
            "{} @ {:.1} Gbps",
            entry.input, entry.gbps
        );
    }
}
