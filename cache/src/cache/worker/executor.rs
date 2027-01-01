use crate::CacheFault;
use crate::cache::{Runtime, jobs::ReadJob};
#[cfg(any(test, feature = "test-hooks"))]
use crate::test_support::HeavyIoStage;
use crate::{ByteIo, CacheError};

impl<R: ByteIo> Runtime<R> {
    pub(super) fn run_executor_worker(&self) {
        while let Some(job) = self.jobs.exec.pop() {
            let (reply, result) = match job {
                ReadJob::Remote {
                    block_index,
                    block_base,
                    read_len,
                    reply,
                } => (
                    reply,
                    self.load_remote_for_read(block_index, block_base, read_len),
                ),
                ReadJob::Flush { block_index, reply } => {
                    (reply, self.read_flush_block(block_index))
                }
            };
            let _ = reply.send(result);
        }
    }

    fn load_remote_for_read(
        &self,
        block_index: u64,
        block_base: u64,
        read_len: usize,
    ) -> Result<Vec<u8>, CacheError> {
        let block_size = self.layout.block_size_usize();
        // 主块由占位保护；附带块只有读取期间没有提交、确认或退回时才可安装。
        let epoch = self.state.lock().unwrap().flush.mutation_epoch();
        let window = self.read_remote_window(block_base, read_len, block_size);
        let mut state = self.state.lock().unwrap();
        let result = (|| {
            let mut buffer = match window {
                Ok(buffer) => buffer,
                Err(error) => {
                    state.resident.abort_remote_load(block_index)?;
                    return Err(error);
                }
            };
            let mut blocks = buffer.chunks_exact(block_size);
            let main = blocks.next().expect("window includes requested block");
            state
                .resident
                .finish_remote_load(block_index, main.to_vec())?;
            if state.flush.mutation_epoch() == epoch {
                for (i, block) in blocks.enumerate() {
                    let index = block_index + 1 + i as u64;
                    if !state
                        .flush
                        .block_has_data(index * block_size as u64, block_size)
                    {
                        state.resident.try_insert_ready(index, block)?;
                    }
                }
            }
            buffer.truncate(block_size);
            Ok(buffer)
        })();
        drop(state);
        self.notify_waiters();
        result
    }

    /// 用 flush 数据 + 一次远端缺口读拼出请求块的权威视图。
    ///
    /// flush 命中部分在 state 锁内拷贝到块缓冲，因此 ack 之后仍然有效；
    /// 未被覆盖的字节才读远端。缺口合并成一次远端读：块内可能有多段缺口
    /// （例如 flush 只覆盖中间一段），逐段读会放大往返次数，而整段读最多
    /// 多读一个块的字节。
    ///
    /// 这里返回的是块视图，不安装 resident、不记录 hit、不做 admission；
    /// 是否进入 resident 由 resident/读策略决定。
    fn read_flush_block(&self, index: u64) -> Result<Vec<u8>, CacheError> {
        let block_base = self.layout.block_base(index)?;
        let block_size = self.layout.block_size_usize();
        let mut block = vec![0u8; block_size];
        let gaps = {
            let state_guard = self.state.lock().unwrap();
            state_guard.ensure_running()?;
            state_guard.flush.overlay_block(block_base, &mut block)?
        };

        if let [gap] = gaps.as_slice() {
            let start = (gap.start - block_base) as usize;
            let end = (gap.end - block_base) as usize;
            self.execute_right_read(
                gap.start,
                &mut block[start..end],
                #[cfg(any(test, feature = "test-hooks"))]
                HeavyIoStage::Worker,
            )?;
        } else if let (Some(first), Some(last)) = (gaps.first(), gaps.last()) {
            // 一次远端读覆盖首尾缺口，读进临时缓冲后再按缺口回填，
            // 避免把中间 flush 已覆盖的字节冲掉。
            let span_len = usize::try_from(last.end - first.start)
                .map_err(|_| CacheFault::ArithmeticOverflow("flush gap span"))?;
            let mut scratch = vec![0u8; span_len];
            self.execute_right_read(
                first.start,
                &mut scratch,
                #[cfg(any(test, feature = "test-hooks"))]
                HeavyIoStage::Worker,
            )?;
            for gap in &gaps {
                let source = usize::try_from(gap.start - first.start)
                    .map_err(|_| CacheFault::ArithmeticOverflow("flush gap source"))?;
                let target = usize::try_from(gap.start - block_base)
                    .map_err(|_| CacheFault::ArithmeticOverflow("flush gap target"))?;
                let length = usize::try_from(gap.end - gap.start)
                    .map_err(|_| CacheFault::ArithmeticOverflow("flush gap length"))?;
                block[target..target + length].copy_from_slice(&scratch[source..source + length]);
            }
        }

        Ok(block)
    }

    fn read_remote_window(
        &self,
        base: u64,
        read_len: usize,
        block: usize,
    ) -> Result<Vec<u8>, CacheError> {
        let mut buffer = vec![0; read_len];
        let read = |buf: &mut [u8]| {
            self.execute_right_read(
                base,
                buf,
                #[cfg(any(test, feature = "test-hooks"))]
                HeavyIoStage::Worker,
            )
        };
        if let Err(err) = read(&mut buffer) {
            if read_len == block {
                return Err(err);
            }
            // 预取可能越过介质尾部，退回调用方真正需要的块。
            buffer.truncate(block);
            read(&mut buffer)?;
        }
        Ok(buffer)
    }
}
