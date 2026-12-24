use super::Runtime;
use crate::CacheFault;
use crate::resident::LoadState;
use crate::touched::TouchedBlock;
use crate::{AtIo, CacheError};

impl<R: AtIo + 'static> Runtime<R> {
    /// 把「缺失块所在的整段」一次性读回来。
    ///
    /// 适用条件：请求覆盖的块里至少有两个在 resident 和 flush 都缺失，且没有块处于
    /// `LoadingRemote`。取最低缺失块的起点到最高缺失块的终点（按配置块大小对齐），
    /// 整段交给 `AtIo`，由 `DiskSession` 按 64 KiB 拆帧；数据回来后按块装 resident，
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

        let (span, start_epoch) = {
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
            let span = match span {
                Some((start, end)) if end - start > block_size_u64 => (start, end),
                _ => return Ok(false),
            };
            // 记录远端读发起前的本地变更纪元；落地前比对。
            (span, state.flush.mutation_epoch())
        };

        let span_len = usize::try_from(span.1 - span.0)
            .map_err(|_| CacheFault::ArithmeticOverflow("read span length"))?;
        let mut data = vec![0u8; span_len];
        self.execute_right_read(
            span.0,
            &mut data,
            #[cfg(any(test, feature = "test-hooks"))]
            crate::test_support::HeavyIoStage::Foreground,
        )?;

        let mut outside = Vec::new();
        {
            let mut state = self.state.lock().unwrap();
            state.ensure_running()?;
            // 远端读发起后，覆盖块可能在读取期间被本地写提交或写回完成；
            // 这时整段远端数据里对应块的字节已经过期，不能当干净块安装，
            // 也不能拿它的缺口字节补 flush overlay。保守起见交给逐块路径重新裁决。
            let remote_still_fresh = state.flush.mutation_epoch() == start_epoch;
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
                        if !remote_still_fresh {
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
