use crate::ByteIo;
use crate::cache::Runtime;
use std::time::Instant;

impl<R: ByteIo> Runtime<R> {
    pub(super) fn run_send_worker(&self) {
        while let Some(range) = self.jobs.send.pop() {
            // 到达后端前才展平，避免合并相邻提交时反复复制。
            let result = self.execute_right_write(range.start, &range.flatten());
            let mut state = self.state.lock().unwrap();
            if result.is_ok() {
                state.flush.ack(range.start, range.len());
            } else {
                state
                    .flush
                    .requeue(range.start, range.len(), Instant::now());
            }
            drop(state);
            self.state_changed.notify_all();
            self.producer_changed.notify_one();
        }
    }
}
