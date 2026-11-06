//! 用 Rust libzstd 测量 corpus-extract 切出的窗口。
//!
//! 输出列与 Go 侧 `corpus-measure` 的 TSV 相同，实现名固定为 `rust`。

use std::env;
use std::fs;
use std::io::{self, Write};
use std::path::Path;

use compact::codec::{Codec, CodecContext};
use compact::error::CompactError;
use compact::policy::{Profile, classify, select};
use compact::wire::{CHUNKED_FLATE_CHUNK_SIZES, codec_label};

struct SliceMeta {
    fs: String,
    region: String,
    class: String,
    size: usize,
    id: String,
    file: String,
}

fn main() {
    let mut args = env::args().skip(1);
    let mut dir = String::new();
    let mut out = String::new();
    while let Some(arg) = args.next() {
        match arg.as_str() {
            "-dir" => dir = args.next().unwrap_or_default(),
            "-out" => out = args.next().unwrap_or_default(),
            _ => {
                eprintln!("usage: corpus-measure -dir slices -out rust.tsv");
                std::process::exit(2);
            }
        }
    }
    if dir.is_empty() || out.is_empty() {
        eprintln!("usage: corpus-measure -dir slices -out rust.tsv");
        std::process::exit(2);
    }
    if let Err(error) = measure(Path::new(&dir), Path::new(&out)) {
        eprintln!("{error}");
        std::process::exit(1);
    }
}

fn measure(dir: &Path, out: &Path) -> io::Result<()> {
    let manifest = fs::read_to_string(dir.join("manifest.jsonl"))?;
    let mut codec = CodecContext::new().map_err(|error| io::Error::other(error.to_string()))?;
    let mut output = String::from(
        "impl\tfs\tregion\tclass\tsize\tid\tpayload_class\tbalanced_code\tbalanced_wire\tnetwork_code\tnetwork_wire\tzstd1\tzstd3\tzstd_high\tflate4k\tflate8k\tzstd1_ns\tzstd3_ns\tzstd_high_ns\n",
    );
    let mut zero_timing = 0usize;
    for line in manifest.lines() {
        if line.trim().is_empty() {
            continue;
        }
        let meta =
            parse_meta(line).map_err(|error| io::Error::new(io::ErrorKind::InvalidData, error))?;
        let raw = fs::read(dir.join(meta.file.replace('/', std::path::MAIN_SEPARATOR_STR)))?;
        if raw.len() != meta.size {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                format!(
                    "{} has {} bytes, manifest says {}",
                    meta.id,
                    raw.len(),
                    meta.size
                ),
            ));
        }
        let class = classify(&raw);
        let balanced = select(class, raw.len(), Profile::Balanced);
        let network = select(class, raw.len(), Profile::Network);
        let balanced_body = codec
            .encode_with_fallback(balanced, &raw)
            .map_err(|error| io::Error::other(error.to_string()))?;
        let network_body = codec
            .encode_with_fallback(network, &raw)
            .map_err(|error| io::Error::other(error.to_string()))?;
        let zstd1 = encode_len(&mut codec, Codec::Zstd1, &raw)?;
        let zstd3 = encode_len(&mut codec, Codec::Zstd3, &raw)?;
        let zstd_high = encode_len(&mut codec, Codec::ZstdHigh, &raw)?;
        let flate4k = encode_flate(&mut codec, &raw, CHUNKED_FLATE_CHUNK_SIZES[0]);
        let flate8k = encode_flate(&mut codec, &raw, CHUNKED_FLATE_CHUNK_SIZES[1]);
        let zstd1_ns = min_encode_ns(&mut codec, Codec::Zstd1, &raw);
        let zstd3_ns = min_encode_ns(&mut codec, Codec::Zstd3, &raw);
        let zstd_high_ns = min_encode_ns(&mut codec, Codec::ZstdHigh, &raw);
        if zstd1_ns <= 0 || zstd3_ns <= 0 || zstd_high_ns <= 0 {
            zero_timing += 1;
        }
        let balanced_code = emitted_code(balanced, &raw, &balanced_body.body);
        let network_code = emitted_code(network, &raw, &network_body.body);
        output.push_str(&format!(
            "rust\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\n",
            meta.fs,
            meta.region,
            meta.class,
            meta.size,
            meta.id,
            class.label(),
            codec_label(balanced_code).unwrap_or("raw"),
            balanced_body.body.len(),
            codec_label(network_code).unwrap_or("raw"),
            network_body.body.len(),
            zstd1,
            zstd3,
            zstd_high,
            flate4k,
            flate8k,
            zstd1_ns,
            zstd3_ns,
            zstd_high_ns
        ));
    }
    if zero_timing > 0 {
        eprintln!("corpus-measure: {zero_timing} windows have a zero timing");
    }
    let mut file = fs::File::create(out)?;
    file.write_all(output.as_bytes())
}

fn emitted_code(selected: Codec, raw: &[u8], body: &[u8]) -> u8 {
    if body.len() == raw.len() && !matches!(selected, Codec::Raw | Codec::SolidByte) {
        Codec::Raw.code()
    } else {
        selected.code()
    }
}

/// 按批摊薄计时。单次计时在本机时钟上会落成 0，同一档的相邻样本还会被
/// 抢占拉高；先加大批量到一轮至少 2 ms，再取三轮里每轮最低的单次耗时。
fn min_encode_ns(codec: &mut CodecContext, kind: Codec, raw: &[u8]) -> i64 {
    let _ = codec.encode(kind, raw);

    let mut batch = 1u32;
    loop {
        let start = std::time::Instant::now();
        for _ in 0..batch {
            let _ = codec.encode(kind, raw);
        }
        if start.elapsed() >= MIN_TIMING_WINDOW || batch >= MAX_TIMING_BATCH {
            break;
        }
        batch = (batch * 2).min(MAX_TIMING_BATCH);
    }

    let mut best = 0i64;
    const ROUNDS: u32 = 3;
    for _ in 0..5 {
        if best > 0 {
            break;
        }
        for _ in 0..ROUNDS {
            let start = std::time::Instant::now();
            for _ in 0..batch {
                let _ = codec.encode(kind, raw);
            }
            let elapsed = start.elapsed().as_nanos() as i64;
            if elapsed <= 0 {
                continue;
            }
            let per = elapsed / i64::from(batch);
            if best == 0 || per < best {
                best = per;
            }
        }
    }
    best
}

const MAX_TIMING_BATCH: u32 = 16_384;
const MIN_TIMING_WINDOW: std::time::Duration = std::time::Duration::from_millis(2);

fn encode_len(codec: &mut CodecContext, kind: Codec, raw: &[u8]) -> io::Result<i64> {
    match codec.encode(kind, raw) {
        Ok(encoded) => Ok(encoded.body.len() as i64),
        Err(CompactError::BodyTooLarge { len }) => Ok(len as i64),
        Err(error) => Err(io::Error::other(error.to_string())),
    }
}

fn encode_flate(codec: &mut CodecContext, raw: &[u8], chunk: usize) -> i64 {
    match codec.encode_chunked(raw, chunk) {
        Ok(encoded) => encoded.body.len() as i64,
        Err(CompactError::BodyTooLarge { len }) => len as i64,
        Err(_) => -1,
    }
}

fn parse_meta(line: &str) -> Result<SliceMeta, String> {
    Ok(SliceMeta {
        fs: json_string(line, "fs")?,
        region: json_string(line, "region")?,
        class: json_string(line, "class")?,
        size: json_int(line, "size")?,
        id: json_string(line, "id")?,
        file: json_string(line, "file")?,
    })
}

fn json_string(line: &str, key: &str) -> Result<String, String> {
    let pattern = format!("\"{key}\":\"");
    let start = line
        .find(&pattern)
        .ok_or_else(|| format!("missing {key}"))?
        + pattern.len();
    let rest = &line[start..];
    let end = rest
        .find('"')
        .ok_or_else(|| format!("unterminated {key}"))?;
    Ok(rest[..end].to_string())
}

fn json_int(line: &str, key: &str) -> Result<usize, String> {
    let pattern = format!("\"{key}\":");
    let start = line
        .find(&pattern)
        .ok_or_else(|| format!("missing {key}"))?
        + pattern.len();
    let rest = line[start..].trim_start();
    let end = rest.find([',', '}']).unwrap_or(rest.len());
    rest[..end]
        .trim()
        .parse()
        .map_err(|_| format!("bad integer {key}"))
}

#[cfg(test)]
mod tests {
    use super::min_encode_ns;
    use compact::codec::{Codec, CodecContext};

    #[test]
    fn batched_timing_is_positive() {
        let mut codec = CodecContext::new().expect("codec");
        let raw: Vec<u8> = (0..4096).map(|index| (index * 7) as u8).collect();
        for kind in [Codec::Zstd1, Codec::Zstd3, Codec::ZstdHigh] {
            assert!(
                min_encode_ns(&mut codec, kind, &raw) > 0,
                "codec {}",
                kind.code()
            );
        }
    }
}
