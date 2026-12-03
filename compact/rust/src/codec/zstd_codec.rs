use std::io::Read;

use zstd::bulk::Compressor;
use zstd::zstd_safe::{DCtx, DParameter, ResetDirective};

use crate::error::CompactError;
use crate::wire::MAX_RAW_BYTES;

const LEVELS: [i32; 3] = [1, 3, crate::wire::ZSTD_HIGH_LEVEL];

/// 解码窗口上限，与 Go 侧 `WithDecoderMaxWindow(MaxRawBytes)` 对齐。
/// libzstd 以 log2 表示窗口字节数；MAX_RAW_BYTES 是 2 的幂，换算无损。
const MAX_WINDOW_LOG: u32 = MAX_RAW_BYTES.ilog2();
const _: () = assert!(MAX_RAW_BYTES.is_power_of_two());

const ZSTD_MAGIC: u32 = 0xFD2F_B528;
const SKIPPABLE_MASK: u32 = 0xFFFF_FFF0;
const SKIPPABLE_START: u32 = 0x184D_2A50;

/// 读取帧头声明的窗口字节数。
///
/// `ZSTD_decompressStream` 在输出缓冲足够大且帧声明了内容长度时会走一次性的
/// `ZSTD_decompress_usingDDict` 捷径，而 libzstd 的一次性解码不检查
/// `ZSTD_d_windowLogMax`。所以这里先按 zstd 帧格式取窗口，堵住那条捷径。
/// 返回 `None` 表示帧头无法解析（交给解码器报 DecompressFailed）。
fn declared_window_size(body: &[u8]) -> Option<u64> {
    let magic = u32::from_le_bytes(body.get(..4)?.try_into().ok()?);
    if magic & SKIPPABLE_MASK == SKIPPABLE_START {
        return Some(0);
    }
    if magic != ZSTD_MAGIC {
        return None;
    }
    let fhd = *body.get(4)?;
    let single_segment = (fhd >> 5) & 1 == 1;
    if !single_segment {
        let descriptor = u32::from(*body.get(5)?);
        let window_log = 10 + (descriptor >> 3);
        let base = 1u64 << window_log;
        return Some(base + (base >> 3) * u64::from(descriptor & 7));
    }
    // 单段帧的窗口就是帧内容长度。
    let dictionary_id_size = match fhd & 3 {
        0 => 0,
        1 => 1,
        2 => 2,
        _ => 4,
    };
    let fcs_size = match fhd >> 6 {
        0 => 1,
        1 => 2,
        2 => 4,
        _ => 8,
    };
    let start = 5 + dictionary_id_size;
    let bytes = body.get(start..start + fcs_size)?;
    let value = bytes
        .iter()
        .enumerate()
        .fold(0u64, |value, (index, byte)| {
            value | (u64::from(*byte) << (8 * index))
        });
    Some(if fcs_size == 2 { value + 256 } else { value })
}

/// 复用 zstd 上下文。一次只服务一个调用，调用方负责按线程或按连接持有。
pub(crate) struct ZstdContext {
    encoders: [Option<Compressor<'static>>; LEVELS.len()],
    decoder: DCtx<'static>,
}

impl ZstdContext {
    pub(crate) fn new() -> Result<Self, CompactError> {
        let mut decoder = DCtx::try_create().ok_or(CompactError::EncoderUnavailable)?;
        // 流式解码器在分配解码缓冲前按这个上限校验帧头声明的窗口；
        // bulk 一次性解压走 ZSTD_decompressDCtx，libzstd 不检查该参数。
        decoder
            .set_parameter(DParameter::WindowLogMax(MAX_WINDOW_LOG))
            .map_err(|_| CompactError::EncoderUnavailable)?;
        Ok(Self {
            encoders: [None, None, None],
            decoder,
        })
    }

    pub(crate) fn encode(&mut self, level: i32, input: &[u8]) -> Result<Vec<u8>, CompactError> {
        let slot = LEVELS
            .iter()
            .position(|candidate| *candidate == level)
            .ok_or(CompactError::EncoderUnavailable)?;
        if self.encoders[slot].is_none() {
            self.encoders[slot] =
                Some(Compressor::new(level).map_err(|_| CompactError::EncoderUnavailable)?);
        }
        self.encoders[slot]
            .as_mut()
            .expect("encoder was just initialized")
            .compress(input)
            .map_err(|_| CompactError::EncoderUnavailable)
    }

    pub(crate) fn decode(
        &mut self,
        body: &[u8],
        expected_len: usize,
    ) -> Result<Vec<u8>, CompactError> {
        if body.is_empty() {
            return Err(CompactError::DecompressFailed);
        }
        let frame_len = zstd::zstd_safe::find_frame_compressed_size(body)
            .map_err(|_| CompactError::DecompressFailed)?;
        if frame_len != body.len() {
            return Err(CompactError::TrailingBytes {
                remaining: body.len().saturating_sub(frame_len),
            });
        }
        // 上一次解码失败时 DCtx 可能停在帧中间，每次解码前重置会话。
        // SessionOnly 保留构造时设置的窗口上限。
        self.decoder
            .reset(ResetDirective::SessionOnly)
            .map_err(|_| CompactError::DecompressFailed)?;
        if declared_window_size(body).is_none_or(|window| window > MAX_RAW_BYTES as u64) {
            return Err(CompactError::DecompressFailed);
        }
        // 流式解码并按 expected_len + 1 限容读取，语义同 Go 侧 LimitReader：
        // 帧头声明的窗口超过 MAX_RAW_BYTES 会在分配解码缓冲前被拒绝。
        let limit = expected_len as u64 + 1;
        let mut decoded = Vec::with_capacity(expected_len + 1);
        zstd::stream::read::Decoder::with_context(body, &mut self.decoder)
            .take(limit)
            .read_to_end(&mut decoded)
            .map_err(|_| CompactError::DecompressFailed)?;
        if decoded.len() > expected_len {
            // 与原先 bulk 目标缓冲不足一致：输出超过声明长度即解压失败。
            return Err(CompactError::DecompressFailed);
        }
        if decoded.len() != expected_len {
            return Err(CompactError::LengthMismatch {
                expected: expected_len,
                actual: decoded.len(),
            });
        }
        Ok(decoded)
    }
}
