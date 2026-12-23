//! Vector generation for `compact-vectors`.
//!
//! Writes `inputs.json`, `rust-encodings.json`, `malformed.json` and (for
//! version 2) `policy.json` into the selected vector directory.

use std::fs;
use std::path::Path;

use base64::Engine;
use base64::engine::general_purpose::STANDARD;
use serde_json::{Value, json};
use sha2::{Digest, Sha256};

use crate::bench::corpus::generate;
use crate::wire::{
    CODEC_DELTA_U32_ZSTD1, CODEC_RAW, CODEC_SHUFFLE16_ZSTD1, CODEC_SOLID_BYTE, CODEC_ZSTD1,
    CODEC_ZSTD3, CODEC_ZSTD_HIGH, VERSION_V2, codec_label,
};
use crate::CompactSession;
use crate::bench::tools::{encode_code as bench_encode_code, encode_code_with_fallback as bench_encode_code_with_fallback};

struct InputSpec {
    name: &'static str,
    class: &'static str,
    size: usize,
}

const INPUT_SPECS: [InputSpec; 18] = [
    InputSpec { name: "empty", class: "zero", size: 0 },
    InputSpec { name: "single-byte", class: "text", size: 1 },
    InputSpec { name: "zero-1k", class: "zero", size: 1024 },
    InputSpec { name: "solid-8k", class: "solid", size: 8192 },
    InputSpec { name: "counter-4k", class: "counter", size: 4096 },
    InputSpec { name: "counter-60k", class: "counter", size: 61440 },
    InputSpec { name: "bitmap-8k", class: "bitmap", size: 8192 },
    InputSpec { name: "dirent-4k", class: "dirent", size: 4096 },
    InputSpec { name: "text-1k", class: "text", size: 1024 },
    InputSpec { name: "text-4k", class: "text", size: 4096 },
    InputSpec { name: "text-8193", class: "text", size: 8193 },
    InputSpec { name: "text-32k", class: "text", size: 32768 },
    InputSpec { name: "text-60k", class: "text", size: 61440 },
    InputSpec { name: "json-8k", class: "json", size: 8192 },
    InputSpec { name: "random-8k", class: "random", size: 8192 },
    InputSpec { name: "random-60k", class: "random", size: 61440 },
    InputSpec { name: "compressed-8k", class: "compressed", size: 8192 },
    InputSpec { name: "sparse-32k", class: "sparse-mixed", size: 32768 },
];

struct InputData {
    name: &'static str,
    class: &'static str,
    size: usize,
    data: Vec<u8>,
    sha256: String,
}

fn sha256_hex(data: &[u8]) -> String {
    let digest = Sha256::digest(data);
    let mut out = String::with_capacity(digest.len() * 2);
    for byte in digest {
        out.push_str(&format!("{byte:02x}"));
    }
    out
}

pub fn write_vectors(directory: &Path, version: u16) -> Result<(), String> {
    if version != 1 && version != 2 {
        return Err(format!("unsupported vector version {version}"));
    }
    fs::create_dir_all(directory).map_err(|err| format!("create {}: {err}", directory.display()))?;

    let inputs: Vec<InputData> = INPUT_SPECS
        .iter()
        .map(|spec| {
            let data = generate(spec.class, spec.size);
            let sha256 = sha256_hex(&data);
            InputData {
                name: spec.name,
                class: spec.class,
                size: spec.size,
                data,
                sha256,
            }
        })
        .collect();

    let inputs_value = json!({
        "version": version,
        "inputs": inputs.iter().map(|input| json!({
            "name": input.name,
            "class": input.class,
            "size": input.size,
            "data_b64": STANDARD.encode(&input.data),
            "sha256": input.sha256,
        })).collect::<Vec<_>>(),
    });
    write_json(&directory.join("inputs.json"), &inputs_value)?;

    let session = CompactSession::new(false, true);
    let candidates: Vec<u8> = if version == 1 {
        vec![
            CODEC_RAW,
            CODEC_ZSTD1,
            CODEC_ZSTD3,
            CODEC_ZSTD_HIGH,
            CODEC_SOLID_BYTE,
        ]
    } else {
        vec![
            CODEC_RAW,
            CODEC_ZSTD1,
            CODEC_ZSTD3,
            CODEC_ZSTD_HIGH,
            CODEC_DELTA_U32_ZSTD1,
            CODEC_SHUFFLE16_ZSTD1,
            CODEC_SOLID_BYTE,
        ]
    };
    let mut encodings = Vec::new();
    for input in &inputs {
        if input.data.is_empty() {
            continue;
        }
        for &code in &candidates {
            let Ok(body) = bench_encode_code(&session, code, &input.data) else {
                continue;
            };
            encodings.push(json!({
                "input": input.name,
                "codec": codec_label(code),
                "code": code,
                "body_b64": STANDARD.encode(&body),
                "plain_len": input.data.len(),
                "plain_sha256": input.sha256,
            }));
        }
    }
    let encodings_value = json!({
        "version": version,
        "encodings": encodings,
    });
    write_json(&directory.join("rust-encodings.json"), &encodings_value)?;

    let trailing_body = {
        let mut body = bench_encode_code_with_fallback(
            &session,
            CODEC_ZSTD3,
            &vec![0u8; 4096],
        )
            .map_err(|err| format!("encode trailing fixture: {err}"))?;
        body.push(0);
        body
    };
    let malformed_cases = vec![
        malformed_case("expected-zero", CODEC_RAW, 0, &[1, 2, 3], "invalid_expected_length"),
        malformed_case("unknown-code", 200, 16, &[0], "unknown_codec"),
        malformed_case("raw-length-mismatch", CODEC_RAW, 8, &[1, 2, 3, 4], "length_mismatch"),
        malformed_case(
            "solid-body-two-bytes",
            CODEC_SOLID_BYTE,
            8,
            &[1, 2],
            "truncated_body",
        ),
        malformed_case(
            "zstd-truncated",
            CODEC_ZSTD3,
            16,
            &[0x28, 0xB5, 0x2F, 0xFD],
            "decompress_failed",
        ),
        malformed_case(
            "zstd-trailing",
            CODEC_ZSTD3,
            4096,
            &trailing_body,
            "trailing_bytes",
        ),
    ];
    let malformed_value = json!({
        "version": version,
        "cases": malformed_cases,
    });
    write_json(&directory.join("malformed.json"), &malformed_value)?;

    if version == VERSION_V2 {
        let mut entries = Vec::new();
        for input in &inputs {
            for gbps in [0.0f64, 1.0] {
                let (code, _) = session
                    .encode(VERSION_V2, &input.data, Some(gbps))
                    .map_err(|err| format!("{} @ {gbps}: {err}", input.name))?;
                entries.push(json!({
                    "input": input.name,
                    "gbps": gbps,
                    "code": code,
                }));
            }
        }
        let policy_value = json!({
            "version": version,
            "entries": entries,
        });
        write_json(&directory.join("policy.json"), &policy_value)?;
    }
    Ok(())
}

fn malformed_case(
    name: &str,
    code: u8,
    expected_len: usize,
    body: &[u8],
    error: &str,
) -> Value {
    json!({
        "name": name,
        "code": code,
        "expected_len": expected_len,
        "body_b64": STANDARD.encode(body),
        "error": error,
    })
}

fn write_json(path: &Path, value: &Value) -> Result<(), String> {
    let pretty = serde_json::to_string_pretty(value)
        .map_err(|err| format!("serialize {}: {err}", path.display()))?;
    fs::write(path, pretty).map_err(|err| format!("write {}: {err}", path.display()))
}
