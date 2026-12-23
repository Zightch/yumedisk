#![cfg(feature = "bench")]

use std::fs;
use std::path::PathBuf;
use std::time::{SystemTime, UNIX_EPOCH};

use compact::bench::corpus::{
    CORPUS_CLASSES, CORPUS_SIZES, CorpusSample, default_samples, generate,
    load_corpus, write_corpus,
};
use compact::bench::report::{
    BenchConfig, LINKS, generate_report,
};
use compact::bench::vectors::write_vectors;

fn temp_dir(name: &str) -> PathBuf {
    let nonce = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|duration| duration.as_nanos())
        .unwrap_or(0);
    let path = std::env::temp_dir().join(format!(
        "compact-rust-test-{name}-{}-{nonce}",
        std::process::id()
    ));
    fs::create_dir_all(&path).unwrap();
    path
}

#[test]
fn default_corpus_has_eighty_deterministic_samples() {
    let samples = default_samples();
    assert_eq!(samples.len(), 80);
    let expected_len: usize = CORPUS_CLASSES.len() * CORPUS_SIZES.len();
    assert_eq!(samples.len(), expected_len);
    for (index, sample) in samples.iter().enumerate() {
        let class = CORPUS_CLASSES[index / CORPUS_SIZES.len()];
        let size = CORPUS_SIZES[index % CORPUS_SIZES.len()];
        assert_eq!(sample.class, class);
        assert_eq!(sample.size, size);
        assert_eq!(sample.data.len(), size);
        assert_eq!(generate(class, size), sample.data);
    }
    // Representative deterministic bytes.
    assert_eq!(generate("zero", 512), vec![0u8; 512]);
    assert_eq!(generate("solid", 512), vec![0x5Au8; 512]);
    assert_eq!(&generate("counter", 16), &[0, 0, 0, 0, 1, 0, 0, 0, 2, 0, 0, 0, 3, 0, 0, 0]);
    assert!(generate("text", 64).starts_with(b"2026-10-24T12:00:00Z"));
    assert!(generate("json", 64).starts_with(b"{\"offset\":0,"));
    assert_eq!(generate("random", 512)[0], 0x1F);
    assert_eq!(generate("sparse-mixed", 512)[8], 0xA6);
    assert_eq!(&generate("compressed", 512)[..4], &[0x28, 0xB5, 0x2F, 0xFD]);
}

#[test]
fn corpus_directory_roundtrips() {
    let dir = temp_dir("corpus");
    write_corpus(&dir).unwrap();
    let loaded = load_corpus(&dir).unwrap();
    assert_eq!(loaded.len(), default_samples().len());
    assert!(loaded.iter().all(|sample| sample.data.len() == sample.size));
    fs::remove_dir_all(&dir).unwrap();
}

#[test]
fn vector_writer_creates_shared_contract_files() {
    let dir = temp_dir("vectors");
    write_vectors(&dir, 2).unwrap();
    let inputs: serde_json::Value =
        serde_json::from_slice(&fs::read(dir.join("inputs.json")).unwrap()).unwrap();
    assert_eq!(inputs["version"], 2);
    assert_eq!(inputs["inputs"].as_array().unwrap().len(), 18);
    assert_eq!(inputs["inputs"][0]["name"], "empty");

    let encodings: serde_json::Value =
        serde_json::from_slice(&fs::read(dir.join("rust-encodings.json")).unwrap()).unwrap();
    let encodings = encodings["encodings"].as_array().unwrap();
    assert!(!encodings.is_empty());
    assert!(encodings.iter().all(|entry| entry["input"] != "empty"));

    let malformed: serde_json::Value =
        serde_json::from_slice(&fs::read(dir.join("malformed.json")).unwrap()).unwrap();
    assert_eq!(malformed["cases"].as_array().unwrap().len(), 6);

    let policy: serde_json::Value =
        serde_json::from_slice(&fs::read(dir.join("policy.json")).unwrap()).unwrap();
    assert_eq!(policy["entries"].as_array().unwrap().len(), 36);
    fs::remove_dir_all(&dir).unwrap();
}

#[test]
fn small_report_has_expected_shape_and_deterministic_byte_regret() {
    let samples = vec![
        CorpusSample {
            class: "zero".to_owned(),
            size: 4096,
            data: generate("zero", 4096),
        },
        CorpusSample {
            class: "text".to_owned(),
            size: 4096,
            data: generate("text", 4096),
        },
    ];
    let config = BenchConfig {
        warmup: 0,
        iters: 1,
        runs: 1,
    };
    let first = generate_report(&samples, &config, &LINKS);
    let second = generate_report(&samples, &config, &LINKS);
    assert_eq!(first.schema, 1);
    assert_eq!(first.samples.len(), 2);
    assert_eq!(first.policy.len(), 3 * LINKS.len());
    assert_eq!(first.policy[0].samples, 2);
    for (left, right) in first.policy.iter().zip(second.policy.iter()) {
        assert_eq!(left.byte_regret, right.byte_regret);
        assert_eq!(left.oracle_wire_bytes, right.oracle_wire_bytes);
        assert_eq!(left.policy_wire_bytes, right.policy_wire_bytes);
    }
    // Replay scenarios whose corpus keys are absent are skipped safely.
    assert!(first.replay.traces.is_empty());
    let encoded = serde_json::to_value(&first).unwrap();
    assert!(encoded.get("samples").is_some());
    assert!(encoded.get("replay").is_some());
}
