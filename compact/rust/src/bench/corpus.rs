//! Deterministic benchmark corpus generation and loading.

use std::fmt::Write as _;
use std::fs;
use std::io;
use std::path::Path;

/// Corpus classes in report order.
pub const CORPUS_CLASSES: [&str; 10] = [
    "zero",
    "solid",
    "counter",
    "bitmap",
    "dirent",
    "text",
    "json",
    "random",
    "compressed",
    "sparse-mixed",
];

/// Corpus lengths in ascending order; the last one is the 64 KiB protocol
/// region (60 KiB payload).
pub const CORPUS_SIZES: [usize; 8] = [
    512, 1024, 2048, 4096, 8192, 16384, 32768, 61440,
];

const CLASS_SEED_MULTIPLIER: u64 = 0x94D0_49BB_1331_11EB;
const CLASS_SEED_XOR: u64 = 0xA55E_8A42_B508_341B;
const SPARSE_SEED_XOR: u64 = 0x242D_FB6F_7B46_6F95;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct CorpusSample {
    pub class: String,
    pub size: usize,
    pub data: Vec<u8>,
}

/// Generate the default 80-sample corpus.
pub fn default_samples() -> Vec<CorpusSample> {
    let mut samples = Vec::with_capacity(CORPUS_CLASSES.len() * CORPUS_SIZES.len());
    for class in CORPUS_CLASSES {
        for size in CORPUS_SIZES {
            samples.push(CorpusSample {
                class: class.to_owned(),
                size,
                data: generate(class, size),
            });
        }
    }
    samples
}

/// Generate one deterministic sample.
pub fn generate(class: &str, size: usize) -> Vec<u8> {
    match class {
        "zero" => vec![0u8; size],
        "solid" => vec![0x5Au8; size],
        "counter" => counter_bytes(size),
        "bitmap" => bitmap_bytes(size),
        "dirent" => dirent_bytes(size),
        "text" => text_bytes(size),
        "json" => json_bytes(size),
        "random" => random_bytes(size),
        "compressed" => compressed_bytes(size),
        "sparse-mixed" => sparse_mixed_bytes(size),
        _ => random_bytes(size),
    }
}

/// Write the default corpus as `<class>-<size>.bin` files.
pub fn write_corpus(directory: &Path) -> io::Result<()> {
    fs::create_dir_all(directory)?;
    for sample in default_samples() {
        let path = directory.join(format!("{}-{}.bin", sample.class, sample.size));
        fs::write(path, sample.data)?;
    }
    Ok(())
}

/// Load a corpus directory containing `<class>-<size>.bin` files.
pub fn load_corpus(directory: &Path) -> io::Result<Vec<CorpusSample>> {
    let mut samples = Vec::new();
    for entry in fs::read_dir(directory)? {
        let entry = entry?;
        if !entry.file_type()?.is_file() {
            continue;
        }
        let file_name = entry.file_name();
        let Some(name) = file_name.to_str() else {
            continue;
        };
        let Some(stem) = name.strip_suffix(".bin") else {
            continue;
        };
        let Some((class, size_text)) = stem.rsplit_once('-') else {
            continue;
        };
        let Ok(size) = size_text.parse::<usize>() else {
            continue;
        };
        let data = fs::read(entry.path())?;
        if data.len() != size {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                format!(
                    "{}: {} bytes, expected {}",
                    entry.path().display(),
                    data.len(),
                    size
                ),
            ));
        }
        samples.push(CorpusSample {
            class: class.to_owned(),
            size,
            data,
        });
    }
    samples.sort_by(|left, right| {
        left.class
            .cmp(&right.class)
            .then(left.size.cmp(&right.size))
    });
    Ok(samples)
}

pub(crate) fn random_seed(size: usize) -> u64 {
    (size as u64)
        .wrapping_mul(CLASS_SEED_MULTIPLIER)
        ^ CLASS_SEED_XOR
}

pub(crate) fn xorshift64(state: &mut u64) -> u64 {
    let mut value = *state;
    value ^= value << 13;
    value ^= value >> 7;
    value ^= value << 17;
    *state = value;
    value
}

fn counter_bytes(size: usize) -> Vec<u8> {
    let mut output = Vec::with_capacity(size + 4);
    let mut value = 0u32;
    while output.len() < size {
        output.extend_from_slice(&value.to_le_bytes());
        value = value.wrapping_add(1);
    }
    output.truncate(size);
    output
}

fn bitmap_bytes(size: usize) -> Vec<u8> {
    let mut output = Vec::with_capacity(size);
    let mut word_index = 0usize;
    while output.len() < size {
        let slot = word_index / 8;
        let zero_word = word_index % 8 == 7 && (slot % 256) % 7 != 0;
        let word = if zero_word { [0u8; 8] } else { [0xFFu8; 8] };
        output.extend_from_slice(&word);
        word_index += 1;
    }
    output.truncate(size);
    output
}

fn dirent_bytes(size: usize) -> Vec<u8> {
    let mut output = Vec::with_capacity(size);
    let mut state = random_seed(size) ^ 0x6469_7265_6E74_0001;
    let mut record_index = 0u32;
    while output.len() < size {
        let mut name = [0u8; 8];
        let random = xorshift64(&mut state).to_le_bytes();
        for (index, slot) in name.iter_mut().enumerate() {
            *slot = b'A' + (random[index] % 26);
        }
        let mut record = [0u8; 32];
        record[..8].copy_from_slice(&name);
        record[8..12].copy_from_slice(&0x20u32.to_le_bytes());
        let sequence = record_index + 2;
        record[12..16].copy_from_slice(&sequence.to_le_bytes());
        record[16..20].copy_from_slice(&(sequence * 4096).to_le_bytes());
        record[20..24].copy_from_slice(&1_760_000_000u32.to_le_bytes());
        output.extend_from_slice(&record);
        record_index += 1;
    }
    output.truncate(size);
    output
}

fn text_bytes(size: usize) -> Vec<u8> {
    let mut output = String::with_capacity(size + 128);
    let mut offset = 0u64;
    while output.len() < size {
        let _ = writeln!(
            output,
            "2026-10-24T12:00:00Z storer read_at offset=0x{offset:08x} len=32768 status=ok"
        );
        offset += 0x8000;
    }
    output.truncate(size);
    output.into_bytes()
}

fn json_bytes(size: usize) -> Vec<u8> {
    let mut output = String::with_capacity(size + 128);
    let mut offset = 0u64;
    while output.len() < size {
        let _ = writeln!(
            output,
            "{{\"offset\":{offset},\"length\":4096,\"state\":\"ready\",\"disk\":\"disk-01\"}}"
        );
        offset += 4096;
    }
    output.truncate(size);
    output.into_bytes()
}

fn random_bytes(size: usize) -> Vec<u8> {
    let mut state = random_seed(size);
    let mut output = Vec::with_capacity(size + 8);
    while output.len() < size {
        output.extend_from_slice(&xorshift64(&mut state).to_le_bytes());
    }
    output.truncate(size);
    output
}

fn compressed_bytes(size: usize) -> Vec<u8> {
    let declared = size.max(1024);
    let mut body = Vec::with_capacity(size + 16);
    body.extend_from_slice(&[0x28, 0xB5, 0x2F, 0xFD]);
    body.push(0x60);
    body.extend_from_slice(&((declared - 256) as u16).to_le_bytes());
    let block_header = ((declared as u32) << 3) | 1;
    body.extend_from_slice(&block_header.to_le_bytes()[..3]);
    body.extend_from_slice(&random_bytes(size));
    body.truncate(size);
    body
}

fn sparse_mixed_bytes(size: usize) -> Vec<u8> {
    let mut output = vec![0u8; size];
    let mut state =
        (size as u64).wrapping_mul(CLASS_SEED_MULTIPLIER) ^ SPARSE_SEED_XOR;
    let mut block_start = 0usize;
    while block_start + 8 < size {
        let random = xorshift64(&mut state).to_le_bytes();
        let copy_len = 8.min(size - (block_start + 8));
        if copy_len > 0 {
            output[block_start + 8..block_start + 8 + copy_len]
                .copy_from_slice(&random[..copy_len]);
        }
        block_start += 128;
    }
    output
}
