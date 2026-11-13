use std::fs;
use std::path::PathBuf;

use base64::Engine;
use base64::engine::general_purpose::STANDARD as BASE64;
use compact::bench::{Candidate, SampleClass, generate_sample};
use compact::codec::{Codec, CodecContext};
use compact::error::CompactError;
use serde::{Deserialize, Serialize};
use sha2::{Digest, Sha256};

#[derive(Debug, Serialize, Deserialize)]
struct InputsFile {
    version: u32,
    inputs: Vec<InputEntry>,
}

#[derive(Debug, Serialize, Deserialize)]
struct InputEntry {
    name: String,
    class: String,
    size: usize,
    data_b64: String,
    sha256: String,
}

#[derive(Debug, Serialize, Deserialize)]
struct EncodingsFile {
    version: u32,
    encodings: Vec<EncodingEntry>,
}

#[derive(Debug, Serialize, Deserialize)]
struct EncodingEntry {
    input: String,
    codec: String,
    code: u8,
    body_b64: String,
    plain_len: usize,
    plain_sha256: String,
}

#[derive(Debug, Serialize, Deserialize)]
struct MalformedFile {
    version: u32,
    cases: Vec<MalformedEntry>,
}

#[derive(Debug, Serialize, Deserialize)]
struct MalformedEntry {
    name: String,
    code: u8,
    expected_len: usize,
    body_b64: String,
    error: String,
}

fn sha256_hex(bytes: &[u8]) -> String {
    let digest = Sha256::digest(bytes);
    digest.iter().map(|byte| format!("{byte:02x}")).collect()
}

fn curated_inputs() -> Vec<(&'static str, SampleClass, usize)> {
    vec![
        ("empty", SampleClass::Zero, 0),
        ("single-byte", SampleClass::Text, 1),
        ("zero-1k", SampleClass::Zero, 1024),
        ("solid-8k", SampleClass::Solid, 8192),
        ("counter-4k", SampleClass::Counter, 4096),
        ("counter-60k", SampleClass::Counter, 60 * 1024),
        ("bitmap-8k", SampleClass::Bitmap, 8192),
        ("dirent-4k", SampleClass::Dirent, 4096),
        ("text-1k", SampleClass::Text, 1024),
        ("text-4k", SampleClass::Text, 4096),
        ("text-8193", SampleClass::Text, 8193),
        ("text-32k", SampleClass::Text, 32 * 1024),
        ("text-60k", SampleClass::Text, 60 * 1024),
        ("json-8k", SampleClass::Json, 8192),
        ("random-8k", SampleClass::Random, 8192),
        ("random-60k", SampleClass::Random, 60 * 1024),
        ("compressed-8k", SampleClass::Compressed, 8192),
        ("sparse-32k", SampleClass::SparseMixed, 32 * 1024),
    ]
}

fn build_inputs() -> Vec<InputEntry> {
    curated_inputs()
        .into_iter()
        .map(|(name, class, size)| {
            let sample = generate_sample(class, size);
            InputEntry {
                name: name.to_string(),
                class: class.label().to_string(),
                size,
                data_b64: BASE64.encode(&sample.data),
                sha256: sha256_hex(&sample.data),
            }
        })
        .collect()
}

fn build_encodings(
    inputs: &[InputEntry],
    context: &mut CodecContext,
    version: u32,
) -> Vec<EncodingEntry> {
    let mut encodings = Vec::new();
    for input in inputs {
        let data = BASE64.decode(&input.data_b64).expect("input base64");
        if data.is_empty() {
            continue;
        }
        for candidate in Candidate::ALL {
            // 版本 1 的码表没有变换码；版本 2 才加入 5/6。
            if version == 1
                && matches!(
                    candidate,
                    Candidate::DeltaU32Zstd1 | Candidate::Shuffle16Zstd1
                )
            {
                continue;
            }
            let Ok(encoded) = candidate.encode(context, &data) else {
                continue;
            };
            encodings.push(EncodingEntry {
                input: input.name.clone(),
                codec: candidate.label().to_string(),
                code: encoded.code,
                body_b64: BASE64.encode(&encoded.body),
                plain_len: data.len(),
                plain_sha256: input.sha256.clone(),
            });
        }
    }
    encodings
}

fn malformed_case(
    name: &str,
    code: u8,
    expected_len: usize,
    body: Vec<u8>,
    error: CompactError,
) -> MalformedEntry {
    MalformedEntry {
        name: name.to_string(),
        code,
        expected_len,
        body_b64: BASE64.encode(body),
        error: error.kind_label().to_string(),
    }
}

fn build_malformed(context: &mut CodecContext) -> Vec<MalformedEntry> {
    let mut cases = vec![
        malformed_case(
            "expected-zero",
            Codec::Raw.code(),
            0,
            vec![1, 2, 3],
            CompactError::InvalidExpectedLength { len: 0 },
        ),
        malformed_case(
            "unknown-code",
            200,
            16,
            vec![0],
            CompactError::UnknownCodec(200),
        ),
        malformed_case(
            "raw-length-mismatch",
            Codec::Raw.code(),
            8,
            vec![1, 2, 3, 4],
            CompactError::LengthMismatch {
                expected: 8,
                actual: 4,
            },
        ),
        malformed_case(
            "solid-body-two-bytes",
            Codec::SolidByte.code(),
            8,
            vec![1, 2],
            CompactError::TruncatedBody { need: 1, actual: 2 },
        ),
        malformed_case(
            "zstd-truncated",
            Codec::Zstd3.code(),
            16,
            vec![0x28, 0xB5, 0x2F, 0xFD],
            CompactError::DecompressFailed,
        ),
    ];

    let text = generate_sample(SampleClass::Text, 4096).data;
    let zstd = context.encode(Codec::Zstd3, &text).expect("zstd encode");
    let mut zstd_trailing = zstd.body.clone();
    zstd_trailing.push(0);
    cases.push(malformed_case(
        "zstd-trailing",
        zstd.code,
        text.len(),
        zstd_trailing,
        CompactError::TrailingBytes { remaining: 1 },
    ));

    cases.push(malformed_case(
        "chunked-short-header",
        Codec::ChunkedFlate.code(),
        4096,
        vec![1, 0, 16],
        CompactError::TruncatedBody { need: 5, actual: 3 },
    ));
    cases.push(malformed_case(
        "chunked-version",
        Codec::ChunkedFlate.code(),
        4096,
        vec![9, 0x00, 0x10, 0x01, 0x00],
        CompactError::UnsupportedChunkedVersion(9),
    ));
    cases.push(malformed_case(
        "chunked-size",
        Codec::ChunkedFlate.code(),
        4096,
        vec![1, 0xD2, 0x04, 0x01, 0x00],
        CompactError::InvalidChunkSize(1234),
    ));
    cases.push(malformed_case(
        "chunked-count",
        Codec::ChunkedFlate.code(),
        4096,
        vec![1, 0x00, 0x10, 0x02, 0x00],
        CompactError::InvalidChunkCount {
            declared: 2,
            expected: 1,
        },
    ));

    let chunked = context.encode_chunked(&text, 4096).expect("chunked encode");
    let mut bad_flags = chunked.body.clone();
    bad_flags[7] = 0x80;
    cases.push(malformed_case(
        "chunked-flags",
        chunked.code,
        text.len(),
        bad_flags,
        CompactError::InvalidChunkFlags(0x80),
    ));

    let mut chunked_trailing = chunked.body.clone();
    chunked_trailing.push(0);
    cases.push(malformed_case(
        "chunked-trailing",
        chunked.code,
        text.len(),
        chunked_trailing,
        CompactError::TrailingBytes { remaining: 1 },
    ));

    // 一个 4096 字节的 deflate 流，按 2048 字节期望长度解码时必须在写满后停止。
    let oversized = context
        .encode_chunked(&vec![0u8; 4096], 4096)
        .expect("chunked encode");
    cases.push(malformed_case(
        "chunked-output-too-large",
        oversized.code,
        2048,
        oversized.body,
        CompactError::OutputTooLarge { limit: 2048 },
    ));

    cases
}

fn main() {
    let mut out = None;
    let mut version = 1u32;
    let mut arguments = std::env::args().skip(1);
    while let Some(argument) = arguments.next() {
        match argument.as_str() {
            "--out" => out = arguments.next().map(PathBuf::from),
            "--version" => {
                version = arguments
                    .next()
                    .and_then(|value| value.parse().ok())
                    .unwrap_or_else(|| {
                        eprintln!("invalid --version");
                        std::process::exit(1);
                    });
            }
            "-h" | "--help" => {
                println!("usage: compact-vectors --out <directory> [--version 1|2]");
                return;
            }
            other => {
                eprintln!("unknown argument: {other}");
                std::process::exit(1);
            }
        }
    }
    let Some(out) = out else {
        eprintln!("usage: compact-vectors --out <directory> [--version 1|2]");
        std::process::exit(1);
    };
    if version != 1 && version != 2 {
        eprintln!("unsupported vector version {version}");
        std::process::exit(1);
    }
    fs::create_dir_all(&out).expect("create output directory");

    let inputs = build_inputs();
    let mut context = CodecContext::new().expect("codec context");
    let encodings = build_encodings(&inputs, &mut context, version);
    let malformed = build_malformed(&mut context);

    let write = |name: &str, value: &serde_json::Value| {
        let path = out.join(name);
        fs::write(&path, serde_json::to_vec_pretty(value).expect("serialize"))
            .expect("write vectors");
        println!("{}", path.display());
    };

    write(
        "inputs.json",
        &serde_json::to_value(InputsFile { version, inputs }).expect("serialize inputs"),
    );
    write(
        "rust-encodings.json",
        &serde_json::to_value(EncodingsFile { version, encodings }).expect("serialize encodings"),
    );
    write(
        "malformed.json",
        &serde_json::to_value(MalformedFile {
            version,
            cases: malformed,
        })
        .expect("serialize malformed"),
    );
}
