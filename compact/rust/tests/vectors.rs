#![cfg(feature = "bench")]

use std::fs;
use std::path::PathBuf;

use base64::Engine;
use base64::engine::general_purpose::STANDARD;
use compact::bench::tools::decode_code;
use compact::{CompactSession, ErrorKind};
use serde::Deserialize;
use sha2::{Digest, Sha256};

#[derive(Deserialize)]
struct InputsFile {
    version: u16,
    inputs: Vec<InputEntry>,
}

#[derive(Deserialize)]
struct InputEntry {
    name: String,
    class: String,
    size: usize,
    data_b64: String,
    sha256: String,
}

#[derive(Deserialize)]
struct EncodingsFile {
    version: u16,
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
    version: u16,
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

#[derive(Deserialize)]
struct PolicyFile {
    version: u16,
    entries: Vec<PolicyEntry>,
}

#[derive(Deserialize)]
struct PolicyEntry {
    input: String,
    gbps: f64,
    code: u8,
}

fn vector_dir(version: &str) -> PathBuf {
    PathBuf::from(env!("CARGO_MANIFEST_DIR"))
        .join("..")
        .join("vectors")
        .join(version)
}

fn load<T: for<'de> Deserialize<'de>>(version: &str, name: &str) -> T {
    let path = vector_dir(version).join(name);
    let bytes = fs::read(&path).unwrap_or_else(|err| panic!("read {}: {err}", path.display()));
    serde_json::from_slice(&bytes).unwrap_or_else(|err| panic!("parse {}: {err}", path.display()))
}

fn decode_b64(encoded: &str) -> Vec<u8> {
    STANDARD
        .decode(encoded)
        .unwrap_or_else(|err| panic!("base64 decode: {err}"))
}

fn sha256_hex(data: &[u8]) -> String {
    let digest = Sha256::digest(data);
    let mut out = String::with_capacity(digest.len() * 2);
    for byte in digest {
        out.push_str(&format!("{byte:02x}"));
    }
    out
}

fn check_inputs(version: u16, dir: &str) -> (InputsFile, Vec<(String, Vec<u8>)>) {
    let file: InputsFile = load(dir, "inputs.json");
    assert_eq!(file.version, version);
    assert!(!file.inputs.is_empty());
    let mut decoded = Vec::with_capacity(file.inputs.len());
    for input in &file.inputs {
        let data = decode_b64(&input.data_b64);
        assert_eq!(data.len(), input.size, "{}: size", input.name);
        assert_eq!(sha256_hex(&data), input.sha256, "{}: sha", input.name);
        assert!(!input.class.is_empty());
        decoded.push((input.name.clone(), data));
    }
    (file, decoded)
}

fn check_encodings(dir: &str, file_name: &str, version: u16) {
    let file: EncodingsFile = load(dir, file_name);
    assert_eq!(file.version, version);
    assert!(!file.encodings.is_empty());
    let session = CompactSession::new(true, true);
    for encoding in &file.encodings {
        let body = decode_b64(&encoding.body_b64);
        let decoded = decode_code(&session, encoding.code, &body, encoding.plain_len).unwrap_or_else(|err| {
            panic!(
                "{dir}/{file_name} {} / {} (code {}): {err}",
                encoding.input, encoding.codec, encoding.code
            )
        });
        assert_eq!(decoded.len(), encoding.plain_len);
        assert_eq!(
            sha256_hex(&decoded),
            encoding.plain_sha256,
            "{dir}/{file_name} {} / {}: sha",
            encoding.input,
            encoding.codec
        );
        // Version 2/3 contexts accept every vector code; version 1 contexts
        // accept 0/1/2/255 and reject 3/5/6.
        if version >= 2 || matches!(encoding.code, 0 | 1 | 2 | 255) {
            let via_version = session
                .decode(version, encoding.code, &body, encoding.plain_len)
                .unwrap_or_else(|err| {
                    panic!(
                        "{dir}/{file_name} {} / {}: version {version}: {err}",
                        encoding.input, encoding.codec
                    )
                });
            assert_eq!(sha256_hex(&via_version), encoding.plain_sha256);
        } else {
            let err = session
                .decode(version, encoding.code, &body, encoding.plain_len)
                .expect_err("version 1 must reject v2-only code");
            assert_eq!(err.kind(), ErrorKind::UnknownCodec);
        }
    }
}

fn check_malformed(dir: &str, version: u16) {
    let file: MalformedFile = load(dir, "malformed.json");
    assert_eq!(file.version, version);
    let session = CompactSession::new(true, true);
    for case in &file.cases {
        let body = decode_b64(&case.body_b64);
        let err = decode_code(&session, case.code, &body, case.expected_len)
            .expect_err(&format!("{} should fail", case.name));
        assert_eq!(err.kind_label(), case.error, "{}: kind", case.name);
        let version_err = session
            .decode(version, case.code, &body, case.expected_len)
            .expect_err(&format!("{} should fail via version", case.name));
        assert_eq!(
            version_err.kind_label(),
            case.error,
            "{}: version kind",
            case.name
        );
    }
}

#[test]
fn v1_inputs_encodings_and_malformed() {
    let (_, _) = check_inputs(1, "v1");
    check_encodings("v1", "rust-encodings.json", 1);
    check_encodings("v1", "go-encodings.json", 1);
    check_malformed("v1", 1);
}

#[test]
fn v2_inputs_encodings_and_malformed() {
    let (_, _) = check_inputs(2, "v2");
    check_encodings("v2", "rust-encodings.json", 2);
    check_encodings("v2", "go-encodings.json", 2);
    check_malformed("v2", 2);
}

#[test]
fn v2_policy_vector_matches_frozen_selection() {
    let (_, decoded) = check_inputs(2, "v2");
    let inputs: std::collections::HashMap<String, Vec<u8>> = decoded.into_iter().collect();
    let policy: PolicyFile = load("v2", "policy.json");
    assert_eq!(policy.version, 2);
    assert!(!policy.entries.is_empty());
    let session = CompactSession::new(false, true);
    for entry in &policy.entries {
        let data = inputs
            .get(&entry.input)
            .unwrap_or_else(|| panic!("unknown input {}", entry.input));
        let (code, _) = session
            .encode(VERSION_V2, data, Some(entry.gbps))
            .unwrap_or_else(|err| panic!("{} @ {}: {err}", entry.input, entry.gbps));
        assert_eq!(
            code, entry.code,
            "{} @ {} Gbps: code {code}, want {}",
            entry.input, entry.gbps, entry.code
        );
    }
}

use compact::VERSION_V2;

// Keep warning-free when the file is compiled without bench tests enabled.
#[allow(dead_code)]
fn _sanity() {
    let _ = CompactSession::new(false, false).advertised_versions();
}
