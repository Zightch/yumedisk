use std::fs;
use std::io;
use std::path::Path;

/// 基准语料的类别。
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum SampleClass {
    Zero,
    Solid,
    Counter,
    Bitmap,
    Dirent,
    Text,
    Json,
    Random,
    Compressed,
    SparseMixed,
}

impl SampleClass {
    pub const ALL: [SampleClass; 10] = [
        SampleClass::Zero,
        SampleClass::Solid,
        SampleClass::Counter,
        SampleClass::Bitmap,
        SampleClass::Dirent,
        SampleClass::Text,
        SampleClass::Json,
        SampleClass::Random,
        SampleClass::Compressed,
        SampleClass::SparseMixed,
    ];

    pub fn label(self) -> &'static str {
        match self {
            Self::Zero => "zero",
            Self::Solid => "solid",
            Self::Counter => "counter",
            Self::Bitmap => "bitmap",
            Self::Dirent => "dirent",
            Self::Text => "text",
            Self::Json => "json",
            Self::Random => "random",
            Self::Compressed => "compressed",
            Self::SparseMixed => "sparse-mixed",
        }
    }

    pub fn from_label(value: &str) -> Option<Self> {
        Self::ALL.into_iter().find(|class| class.label() == value)
    }
}

/// 一条语料：类别、长度和字节内容。
#[derive(Clone)]
pub struct Sample {
    pub class: SampleClass,
    pub size: usize,
    pub data: Vec<u8>,
}

impl Sample {
    pub fn name(&self) -> String {
        format!("{}-{}", self.class.label(), self.size)
    }
}

/// 默认长度集合，覆盖策略分档的边界。
pub fn default_sizes() -> [usize; 8] {
    [512, 1024, 2048, 4096, 8192, 16384, 32768, 60 * 1024]
}

const BASE_SEED: u64 = 0x9E37_79B9_7F4A_7C15;

struct Rng(u64);

impl Rng {
    fn new(seed: u64) -> Self {
        Self(seed | 1)
    }

    fn next_u64(&mut self) -> u64 {
        let mut value = self.0;
        value ^= value << 13;
        value ^= value >> 7;
        value ^= value << 17;
        self.0 = value;
        value
    }

    fn fill(&mut self, output: &mut [u8]) {
        for chunk in output.chunks_mut(8) {
            let bytes = self.next_u64().to_le_bytes();
            chunk.copy_from_slice(&bytes[..chunk.len()]);
        }
    }
}

fn seed_for(class: SampleClass, size: usize, seed: u64) -> u64 {
    let class_id = SampleClass::ALL
        .iter()
        .position(|candidate| *candidate == class)
        .unwrap_or(0) as u64;
    (seed ^ BASE_SEED)
        ^ (class_id.wrapping_mul(0xBF58_476D_1CE4_E5B9))
        ^ (size as u64).wrapping_mul(0x94D0_49BB_1331_11EB)
}

#[allow(clippy::manual_is_multiple_of)]
fn generate_payload(class: SampleClass, size: usize, seed: u64) -> Vec<u8> {
    match class {
        SampleClass::Zero => vec![0u8; size],
        SampleClass::Solid => vec![0x5A; size],
        SampleClass::Counter => {
            let mut output = Vec::with_capacity(size);
            let mut value = 0u32;
            while output.len() < size {
                output.extend_from_slice(&value.to_le_bytes());
                value = value.wrapping_add(1);
            }
            output.truncate(size);
            output
        }
        SampleClass::Bitmap => {
            let mut output = Vec::with_capacity(size);
            while output.len() < size {
                let block = (output.len() / 64) as u8;
                for index in 0..64 {
                    output.push(if index < 56 || block % 7 == 0 {
                        0xFF
                    } else {
                        0x00
                    });
                }
            }
            output.truncate(size);
            output
        }
        SampleClass::Dirent => {
            let mut rng = Rng::new(seed_for(class, size, seed));
            let mut output = Vec::with_capacity(size);
            let mut cluster = 2u32;
            while output.len() < size {
                let mut record = [0u8; 32];
                for slot in record.iter_mut().take(8) {
                    *slot = b'A' + (rng.next_u64() % 26) as u8;
                }
                record[8..12].copy_from_slice(&0x20u32.to_le_bytes());
                record[12..16].copy_from_slice(&cluster.to_le_bytes());
                record[16..20].copy_from_slice(&(cluster * 4096).to_le_bytes());
                record[20..24].copy_from_slice(&1_760_000_000u32.to_le_bytes());
                output.extend_from_slice(&record);
                cluster = cluster.wrapping_add(1);
            }
            output.truncate(size);
            output
        }
        SampleClass::Text => {
            let mut output = Vec::with_capacity(size);
            let mut offset = 0u64;
            while output.len() < size {
                let line = format!(
                    "2026-10-24T12:00:00Z storer read_at offset=0x{offset:08x} len=32768 status=ok\n"
                );
                output.extend_from_slice(line.as_bytes());
                offset += 32768;
            }
            output.truncate(size);
            output
        }
        SampleClass::Json => {
            let mut output = Vec::with_capacity(size);
            let mut offset = 0u64;
            while output.len() < size {
                let line = format!(
                    "{{\"offset\":{offset},\"length\":4096,\"state\":\"ready\",\"disk\":\"disk-01\"}}\n"
                );
                output.extend_from_slice(line.as_bytes());
                offset += 4096;
            }
            output.truncate(size);
            output
        }
        SampleClass::Random => {
            let mut output = vec![0u8; size];
            Rng::new(seed_for(class, size, seed)).fill(&mut output);
            output
        }
        SampleClass::Compressed => {
            // 随机字节再压一次，得到真正接近不可压缩的载荷；直接压缩重复文本会
            // 留下大量可重复模式，不能代表已压缩数据。
            let source_size = size.max(1024);
            let mut source = vec![0u8; source_size];
            Rng::new(seed_for(SampleClass::Random, size, seed)).fill(&mut source);
            let compressed = zstd::bulk::compress(&source, 3).unwrap_or_else(|_| source.clone());
            let mut output = Vec::with_capacity(size);
            while output.len() < size {
                output.extend_from_slice(&compressed);
            }
            output.truncate(size);
            output
        }
        SampleClass::SparseMixed => {
            let mut output = vec![0u8; size];
            let mut rng = Rng::new(seed_for(class, size, seed));
            let mut position = 0usize;
            while position + 16 <= size {
                rng.fill(&mut output[position + 8..position + 16]);
                position += 128;
            }
            output
        }
    }
}

/// 生成一条指定类别和长度的语料。
pub fn generate_sample(class: SampleClass, size: usize) -> Sample {
    Sample {
        class,
        size,
        data: generate_payload(class, size, 0),
    }
}

/// 生成默认语料：10 个类别 × 8 个长度。
pub fn generate_corpus() -> Vec<Sample> {
    let mut samples = Vec::with_capacity(SampleClass::ALL.len() * default_sizes().len());
    for class in SampleClass::ALL {
        for size in default_sizes() {
            samples.push(Sample {
                class,
                size,
                data: generate_payload(class, size, 0),
            });
        }
    }
    samples
}

/// 把语料写成 `<class>-<size>.bin`，供 Go 侧 runner 复用同一份输入。
pub fn write_corpus_dir(path: &Path) -> io::Result<()> {
    fs::create_dir_all(path)?;
    for sample in generate_corpus() {
        fs::write(path.join(format!("{}.bin", sample.name())), &sample.data)?;
    }
    Ok(())
}

/// 从目录读取语料。文件名必须是 `<class>-<size>.bin`。
pub fn load_corpus_dir(path: &Path) -> io::Result<Vec<Sample>> {
    let mut samples = Vec::new();
    for entry in fs::read_dir(path)? {
        let entry = entry?;
        if !entry.file_type()?.is_file() {
            continue;
        }
        let file_name = entry.file_name().to_string_lossy().into_owned();
        let Some(stem) = file_name.strip_suffix(".bin") else {
            continue;
        };
        let Some((class_label, size_label)) = stem.rsplit_once('-') else {
            continue;
        };
        let Some(class) = SampleClass::from_label(class_label) else {
            continue;
        };
        let Ok(size) = size_label.parse::<usize>() else {
            continue;
        };
        let data = fs::read(entry.path())?;
        if data.len() != size {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                format!("{file_name} has {} bytes, expected {size}", data.len()),
            ));
        }
        samples.push(Sample { class, size, data });
    }
    samples.sort_by_key(|sample| (sample.class.label(), sample.size));
    Ok(samples)
}
