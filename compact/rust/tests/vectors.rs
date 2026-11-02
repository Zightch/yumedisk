#![cfg(feature = "bench")]

use std::fs;
use std::path::PathBuf;

use base64::Engine;
use base64::engine::general_purpose::STANDARD as BASE64;
use compact::codec::CodecContext;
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
struct MalformedFile {
    version: u32,
    cases: Vec<MalformedEntry>,
}

#[derive(Deserialize)]
struct MalformedEntry {
    name: String,
    code: u8,
    expected_len: usize,
    body_b64: String,
    error: String,
}

fn vector_dir() -> PathBuf {
    PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../vectors/v1")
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
    assert_eq!(file.version, 1);
    assert!(!file.inputs.is_empty());
    for input in &file.inputs {
        let data = BASE64.decode(&input.data_b64).expect("base64");
        assert_eq!(data.len(), input.size, "{}", input.name);
        assert_eq!(sha256_hex(&data), input.sha256, "{}", input.name);
    }
}

fn check_encoding_file(file_name: &str) {
    let inputs: InputsFile = load("inputs.json");
    let by_name: std::collections::BTreeMap<&str, &InputEntry> = inputs
        .inputs
        .iter()
        .map(|input| (input.name.as_str(), input))
        .collect();
    let encodings: EncodingsFile = load(file_name);
    assert_eq!(encodings.version, 1);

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
        assert_eq!(sha256_hex(&decoded), input.sha256);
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
fn malformed_vectors_fail_with_the_expected_category() {
    let malformed: MalformedFile = load("malformed.json");
    assert_eq!(malformed.version, 1);
    let mut context = CodecContext::new().unwrap();
    for case in &malformed.cases {
        let body = BASE64.decode(&case.body_b64).expect("body base64");
        let error = context
            .decode(case.code, &body, case.expected_len)
            .expect_err(&case.name);
        assert_eq!(error.kind_label(), case.error, "{}", case.name);
    }
}
