use std::env;
use std::fs;
use std::io::{self, Write};
use std::path::{Path, PathBuf};
use std::process::ExitCode;
use std::time::{Duration, Instant};

use compact::bench::tools::{compressed_len, encode_code_with_fallback};
use compact::bench::{Profile, classify, codec_label, feature_class_of, select};
use compact::{
    CODEC_RAW, CODEC_SOLID_BYTE, CODEC_ZSTD_HIGH, CODEC_ZSTD1, CODEC_ZSTD3, CompactSession,
};
use flate2::Compression;
use flate2::write::DeflateEncoder;

const HEADER: &str = "impl\tfs\tregion\tclass\tsize\tid\tpayload_class\tbalanced_code\tbalanced_wire\tnetwork_code\tnetwork_wire\tzstd1\tzstd3\tzstd_high\tflate4k\tflate8k\tzstd1_ns\tzstd3_ns\tzstd_high_ns\tfeature\n";

#[derive(Debug, serde::Deserialize)]
struct SliceMeta {
    id: String,
    fs: String,
    region: String,
    class: String,
    #[serde(deserialize_with = "parse_size")]
    size: usize,
    file: String,
}

fn main() -> ExitCode {
    match run() {
        Ok(()) => ExitCode::SUCCESS,
        Err(message) => {
            eprintln!("corpus-measure: {message}");
            ExitCode::from(1)
        }
    }
}

fn run() -> Result<(), String> {
    let args: Vec<String> = env::args().skip(1).collect();
    let mut dir: Option<PathBuf> = None;
    let mut out: Option<PathBuf> = None;
    let mut index = 0;
    while index < args.len() {
        let arg = args[index].as_str();
        index += 1;
        match arg {
            "-dir" | "--dir" => {
                let Some(value) = args.get(index) else {
                    return Err(format!("{arg} needs a directory"));
                };
                dir = Some(PathBuf::from(value));
                index += 1;
            }
            "-out" | "--out" => {
                let Some(value) = args.get(index) else {
                    return Err(format!("{arg} needs a path"));
                };
                out = Some(PathBuf::from(value));
                index += 1;
            }
            "-h" | "--help" => {
                println!("usage: corpus-measure -dir slices -out rust.tsv");
                return Ok(());
            }
            other => return Err(format!("unknown option {other}")),
        }
    }
    let (Some(dir), Some(out)) = (dir, out) else {
        return Err("usage: corpus-measure -dir slices -out rust.tsv".to_owned());
    };
    measure(&dir, &out)
}

fn measure(directory: &Path, out_path: &Path) -> Result<(), String> {
    let results = read_manifest(&directory.join("manifest.jsonl"))?;
    let session = CompactSession::new(false, true);
    let mut output = String::from(HEADER);
    let mut zero_timing = 0usize;

    for meta in &results {
        let path = directory.join(meta.file.replace('/', std::path::MAIN_SEPARATOR_STR));
        let raw = fs::read(&path).map_err(|err| format!("read {}: {err}", path.display()))?;
        if raw.len() != meta.size {
            return Err(format!(
                "{} has {} bytes, manifest says {}",
                meta.id,
                raw.len(),
                meta.size
            ));
        }

        let payload_class = classify(&raw);
        let feature = feature_class_of(&raw);

        let balanced_selected = select(payload_class, raw.len(), Profile::Balanced);
        let balanced_body = encode_code_with_fallback(&session, balanced_selected, &raw)
            .map_err(|err| format!("balanced encode {}: {err}", meta.id))?;
        let balanced_code = resolved_code(balanced_selected, balanced_body.len(), raw.len());

        let network_selected = select(payload_class, raw.len(), Profile::Network);
        let network_body = encode_code_with_fallback(&session, network_selected, &raw)
            .map_err(|err| format!("network encode {}: {err}", meta.id))?;
        let network_code = resolved_code(network_selected, network_body.len(), raw.len());

        let measure_code = |code| {
            min_encode_ns(&session, code, &raw)
                .map_err(|err| format!("{} encode {}: {err}", codec_label(code), meta.id))
        };
        let (zstd1_len, zstd1_ns) = measure_code(CODEC_ZSTD1)?;
        let (zstd3_len, zstd3_ns) = measure_code(CODEC_ZSTD3)?;
        let (zstd_high_len, zstd_high_ns) = measure_code(CODEC_ZSTD_HIGH)?;
        let flate4k =
            flate_wire_len(&raw, 4 * 1024).map_err(|err| format!("flate4k {}: {err}", meta.id))?;
        let flate8k =
            flate_wire_len(&raw, 8 * 1024).map_err(|err| format!("flate8k {}: {err}", meta.id))?;

        if zstd1_ns == 0 || zstd3_ns == 0 || zstd_high_ns == 0 {
            zero_timing += 1;
        }

        output.push_str(&format!(
            "rust\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\n",
            meta.fs,
            meta.region,
            meta.class,
            meta.size,
            meta.id,
            payload_class.label(),
            codec_label(balanced_code),
            balanced_body.len(),
            codec_label(network_code),
            network_body.len(),
            zstd1_len,
            zstd3_len,
            zstd_high_len,
            flate4k,
            flate8k,
            zstd1_ns,
            zstd3_ns,
            zstd_high_ns,
            feature.label()
        ));
    }

    if zero_timing > 0 {
        eprintln!(
            "corpus-measure: {zero_timing}/{} windows have a zero timing",
            results.len()
        );
    }
    if let Some(parent) = out_path.parent() {
        if !parent.as_os_str().is_empty() {
            let _ = fs::create_dir_all(parent);
        }
    }
    fs::write(out_path, output).map_err(|err| format!("write {}: {err}", out_path.display()))
}

fn resolved_code(selected: u8, body_len: usize, raw_len: usize) -> u8 {
    if body_len == raw_len && !matches!(selected, CODEC_RAW | CODEC_SOLID_BYTE) {
        CODEC_RAW
    } else {
        selected
    }
}

fn flate_wire_len(raw: &[u8], chunk_size: usize) -> io::Result<usize> {
    let count = raw.len().div_ceil(chunk_size);
    let mut total = 5 + count * 3;
    for chunk in raw.chunks(chunk_size) {
        let mut encoder = DeflateEncoder::new(Vec::new(), Compression::best());
        encoder.write_all(chunk)?;
        let compressed = encoder.finish()?;
        total += if compressed.len() < chunk.len() {
            compressed.len()
        } else {
            chunk.len()
        };
    }
    Ok(total)
}

const MIN_TIMING_BATCH: u64 = 64;
const MAX_TIMING_BATCH: u64 = 512;
const MIN_TIMING_WINDOW: Duration = Duration::from_millis(2);

fn min_encode_ns(session: &CompactSession, code: u8, raw: &[u8]) -> compact::Result<(usize, u64)> {
    let len = compressed_len(session, code, raw)?;
    let mut batch = 1u64;
    loop {
        let start = Instant::now();
        for _ in 0..batch {
            compressed_len(session, code, raw)?;
        }
        let elapsed = start.elapsed();
        if batch >= MIN_TIMING_BATCH && (elapsed >= MIN_TIMING_WINDOW || batch >= MAX_TIMING_BATCH)
        {
            break;
        }
        batch = (batch * 2).min(MAX_TIMING_BATCH);
    }

    let mut best = 0u64;
    for _attempt in 0..5 {
        if best != 0 {
            break;
        }
        for _round in 0..3 {
            let start = Instant::now();
            for _ in 0..batch {
                compressed_len(session, code, raw)?;
            }
            let elapsed = start.elapsed().as_nanos() as u64;
            if elapsed == 0 {
                continue;
            }
            let per = elapsed / batch;
            if best == 0 || per < best {
                best = per;
            }
        }
    }
    Ok((len, best))
}

fn read_manifest(path: &Path) -> Result<Vec<SliceMeta>, String> {
    let text = fs::read_to_string(path).map_err(|err| format!("read {}: {err}", path.display()))?;
    let mut metas = Vec::new();
    for (line_number, line) in text.lines().enumerate() {
        let line = line.trim();
        if line.is_empty() {
            continue;
        }
        metas.push(
            serde_json::from_str(line)
                .map_err(|err| format!("{}:{}: {err}", path.display(), line_number + 1))?,
        );
    }
    Ok(metas)
}

// Older manifests may have stored the byte count as a decimal string.
fn parse_size<'de, D: serde::Deserializer<'de>>(d: D) -> Result<usize, D::Error> {
    #[derive(serde::Deserialize)]
    #[serde(untagged)]
    enum Size {
        Bytes(usize),
        Text(String),
    }
    match serde::Deserialize::deserialize(d)? {
        Size::Bytes(n) => Ok(n),
        Size::Text(s) => s.parse().map_err(serde::de::Error::custom),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_unicode_and_does_not_mistake_a_value_for_a_field() {
        let meta: SliceMeta=serde_json::from_str(r#"{"id":"file","file":"\ud83d\udcbe.bin","fs":"a","region":"b","class":"c","size":"1024"}"#).unwrap();
        assert_eq!(meta.file, "💾.bin");
        assert_eq!(meta.size, 1024);
    }

    #[test]
    fn oversized_zstd_candidate_is_measurable_but_not_sendable() {
        let mut state = 1u32;
        let raw: Vec<u8> = (0..compact::MAX_RAW_BYTES)
            .map(|_| {
                state ^= state << 13;
                state ^= state >> 17;
                state ^= state << 5;
                state as u8
            })
            .collect();
        let session = CompactSession::new(false, true);
        assert!(compressed_len(&session, CODEC_ZSTD1, &raw).unwrap() > raw.len());
        assert_eq!(
            compact::bench::tools::encode_code(&session, CODEC_ZSTD1, &raw)
                .unwrap_err()
                .kind(),
            compact::ErrorKind::BodyTooLarge
        );
        assert_eq!(
            encode_code_with_fallback(&session, CODEC_ZSTD1, &raw).unwrap(),
            raw
        );
    }
}
