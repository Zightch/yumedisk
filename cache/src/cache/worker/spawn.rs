use super::super::{Runtime, heavy_io_gate::IO_PARALLELISM};
use crate::ByteIo;
use std::sync::Arc;
use std::thread::{self, JoinHandle};

impl<R: ByteIo + 'static> Runtime<R> {
    pub(in crate::cache) fn spawn_workers(
        self: &Arc<Self>,
    ) -> std::io::Result<Vec<JoinHandle<()>>> {
        let mut handles = Vec::new();
        let mut spawn = |name: String, run: fn(&Self)| {
            let runtime = self.clone();
            thread::Builder::new()
                .name(name)
                .spawn(move || run(&runtime))
                .map(|worker| handles.push(worker))
        };
        let result = (|| {
            spawn("cache-scheduler".into(), Self::run_scheduler_worker)?;
            for index in 0..IO_PARALLELISM {
                spawn(format!("cache-executor-{index}"), Self::run_executor_worker)?;
            }
            for index in 0..self.config.flush_io_parallelism {
                spawn(format!("cache-send-{index}"), Self::run_send_worker)?;
            }
            Ok(())
        })();
        if let Err(error) = result {
            self.shutdown(handles);
            return Err(error);
        }
        Ok(handles)
    }
}
