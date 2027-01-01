use super::Runtime;
use crate::CacheFault;
use crate::resident::LoadState;
use crate::touched::TouchedBlock;
use crate::{ByteIo, CacheError};

fn span_range_mutated(mutations: &[(u64, u64)], start: u64, end: u64) -> bool {
    mutations
        .iter()
        .any(|&(mutation_start, mutation_end)| mutation_start < end && mutation_end > start)
}

impl<R: ByteIo + 'static> Runtime<R> {
    /// 把「缺失块所在的整段」一次性读回来。
    ///
    /// 适用条件：请求覆盖的块里至少有两个在 resident 和 flush 都缺失，且没有块处于
    /// `LoadingRemote`。取最低缺失块的起点到最高缺失块的终点（按配置块大小对齐），
    /// 整段交给 `ByteIo`，由 `DiskSession` 按 64 KiB 拆帧；数据回来后按块装 resident，
    /// 再按 touched 区间回填调用方 buffer。
    ///
    /// 中间被 flush 覆盖的块也在整段里（会多读几 KiB），但落地时用 flush overlay
    /// 覆盖，绝不用远端字节。
    ///
    /// 返回 `Ok(false)` 表示这次请求不适用，调用方走逐块路径。
    pub(super) fn read_span_touched_blocks(
        &self,
        touched_blocks: &[TouchedBlock],
        buffer: &mut [u8],
        block_size: usize,
    ) -> Result<bool, CacheError> {
        if touched_blocks.len() < 2 {
            return Ok(false);
        }
        let block_size_u64 = block_size as u64;

        let span = {
            let state = self.state.lock().unwrap();
            state.ensure_running()?;
            let mut span: Option<(u64, u64)> = None;
            for touched in touched_blocks {
                match state.resident.load_state(touched.block_index) {
                    // 有块正在远端加载：交给逐块路径去等待。
                    Some(LoadState::LoadingRemote) => return Ok(false),
                    Some(LoadState::Ready) => continue,
                    None => {}
                }
                if state.flush.block_has_data(touched.block_base, block_size) {
                    continue;
                }
                span = Some(match span {
                    None => (touched.block_base, touched.block_base + block_size_u64),
                    Some((start, _)) => (start, touched.block_base + block_size_u64),
                });
            }
            match span {
                Some((start, end)) if end - start > block_size_u64 => (start, end),
                _ => return Ok(false),
            }
        };

        let span_len = usize::try_from(span.1 - span.0)
            .map_err(|_| CacheFault::ArithmeticOverflow("read span length"))?;
        let mut data = vec![0u8; span_len];
        let start_epoch = {
            let mut state = self.state.lock().unwrap();
            state.ensure_running()?;
            // 登记本次 span 读的起点；读取期间只记录实际变动过的 flush 范围。
            state.flush.begin_span_read()
        };
        let read_result = self.execute_right_read(
            span.0,
            &mut data,
            #[cfg(any(test, feature = "test-hooks"))]
            crate::test_support::HeavyIoStage::Foreground,
        );

        let mut outside = Vec::new();
        {
            let mut state = self.state.lock().unwrap();
            let mutations = state.flush.finish_span_read(start_epoch);
            read_result?;
            state.ensure_running()?;
            // 远端读期间被 flush 提交/确认/退回覆盖的块不能使用这次 span 读到的
            // 字节，交给逐块路径重新裁决；未受影响的缺失块仍按整段落盘。
            for touched in touched_blocks {
                let base = touched.block_base;
                if base < span.0 || base >= span.1 {
                    outside.push(touched);
                    continue;
                }
                let offset = usize::try_from(base - span.0)
                    .map_err(|_| CacheFault::ArithmeticOverflow("read span offset"))?;
                let block = &mut data[offset..offset + block_size];

                match state.resident.load_state(touched.block_index) {
                    Some(LoadState::Ready) => {
                        state.resident.copy_ready(touched, buffer)?;
                    }
                    Some(LoadState::LoadingRemote) => {
                        // 远端读取期间，另一条路径可能刚插入占位块。
                        outside.push(touched);
                    }
                    None => {
                        if span_range_mutated(&mutations, base, base + block_size_u64) {
                            outside.push(touched);
                        } else if state.flush.block_has_data(base, block_size) {
                            // flush 覆盖的字节在远端是旧值，改成 overlay 之后的视图。
                            state.flush.overlay_block(base, block)?;
                            buffer[touched.buffer_range()]
                                .copy_from_slice(&block[touched.block_range()]);
                        } else {
                            // 安装是 best-effort：FIFO 满就只返回、不缓存。
                            let _ = state
                                .resident
                                .try_insert_ready(touched.block_index, block)?;
                            buffer[touched.buffer_range()]
                                .copy_from_slice(&block[touched.block_range()]);
                        }
                    }
                }
            }
        }

        for touched in outside {
            self.read_touched_block(touched, buffer)?;
        }
        Ok(true)
    }
}
