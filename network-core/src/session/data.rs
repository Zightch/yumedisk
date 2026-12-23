//! One observer per logical I/O. Only the last chunk in each phase signals
//! progress. All three wait predicates change under the session mutex.
use super::{Binding, SessionInner};
use crate::connection::{
    ExpectedSession, Priority, RequestMetadata, RequestObserver, RequestSpec, Response,
};
use crate::{MAX_DATA_PLANE_RAW_BYTES, NetworkClientError, SessionCloseReason, codec, protocol};
use std::sync::{
    Arc, Condvar, Mutex,
    atomic::{AtomicUsize, Ordering},
};

pub(super) const MAX_DATA_IO_WORKERS: usize = 8;

#[derive(Default)]
pub(super) struct DataProgress {
    pub(super) unsent: usize,
    pub(super) unanswered: usize,
    pub(super) active: usize,
}

struct BatchTracker {
    session: Arc<SessionInner>,
    binding: Binding,
    version: u16,
    unsent: AtomicUsize,
    unanswered: AtomicUsize,
}

impl BatchTracker {
    fn advance(&self, update: impl FnOnce(&mut DataProgress)) {
        let mut state = self.session.state.lock().unwrap_or_else(|e| e.into_inner());
        if !self.binding.retired.load(Ordering::Acquire) {
            update(&mut state.progress);
            self.session.condvar.notify_all();
        }
    }
}

impl RequestObserver for BatchTracker {
    fn request_enqueued(&self) {
        if self.unsent.fetch_sub(1, Ordering::AcqRel) == 1 {
            self.advance(|progress| progress.unsent -= 1);
        }
    }

    fn response_received(&self) -> Result<(), NetworkClientError> {
        if self.unanswered.fetch_sub(1, Ordering::AcqRel) == 1 {
            self.advance(|progress| progress.unanswered -= 1);
        }
        Ok(())
    }
}

impl Drop for BatchTracker {
    fn drop(&mut self) {
        // Local failures and unclaimed chunks never get both callbacks.
        let unsent = *self.unsent.get_mut() != 0;
        let unanswered = *self.unanswered.get_mut() != 0;
        self.advance(|progress| {
            progress.unsent -= usize::from(unsent);
            progress.unanswered -= usize::from(unanswered);
            progress.active -= 1;
        });
    }
}

struct Chunk {
    output_offset: usize,
    offset: u64,
    len: usize,
}

#[derive(Debug, Clone)]
struct OpError {
    error: NetworkClientError,
    corruption: bool,
}

impl OpError {
    fn request(error: NetworkClientError) -> Self {
        Self {
            error,
            corruption: false,
        }
    }

    fn corruption(error: NetworkClientError) -> Self {
        Self {
            error,
            corruption: true,
        }
    }
}

struct BatchState<T> {
    next: usize,
    slots: Vec<Option<T>>,
    error: Option<OpError>,
    jobs: usize,
}

struct ChunkBatch<T> {
    state: Mutex<BatchState<T>>,
    done: Condvar,
}

impl<T> ChunkBatch<T> {
    fn new(count: usize, jobs: usize) -> Self {
        Self {
            state: Mutex::new(BatchState {
                next: 0,
                slots: (0..count).map(|_| None).collect(),
                error: None,
                jobs,
            }),
            done: Condvar::new(),
        }
    }

    fn claim_next(&self) -> Option<usize> {
        let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
        if state.error.is_some() || state.next == state.slots.len() {
            return None;
        }
        let index = state.next;
        state.next += 1;
        Some(index)
    }

    fn record_error(&self, error: OpError) {
        let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
        // A malformed response from another admitted chunk must not be
        // hidden by an earlier business error.
        if state
            .error
            .as_ref()
            .is_none_or(|first| !first.corruption && error.corruption)
        {
            state.error = Some(error);
        }
    }

    fn finish_job(&self) {
        let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
        state.jobs -= 1;
        if state.jobs == 0 {
            self.done.notify_one();
        }
    }

    fn wait(&self) -> Result<Vec<T>, OpError> {
        let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
        while state.jobs != 0 {
            state = self.done.wait(state).unwrap_or_else(|e| e.into_inner());
        }
        if let Some(error) = state.error.take() {
            return Err(error);
        }
        Ok(state
            .slots
            .drain(..)
            .map(|v| v.expect("completed chunk"))
            .collect())
    }
}

impl SessionInner {
    fn acquire_data(
        self: &Arc<Self>,
        chunk_count: usize,
    ) -> Result<Arc<BatchTracker>, NetworkClientError> {
        let mut state = self.wait_for_data()?;
        let binding = state.binding.clone().expect("ready binding");
        state.progress.active += 1;
        state.progress.unsent += 1;
        state.progress.unanswered += 1;
        Ok(Arc::new(BatchTracker {
            session: Arc::clone(self),
            binding,
            version: state.selected_version,
            unsent: AtomicUsize::new(chunk_count),
            unanswered: AtomicUsize::new(chunk_count),
        }))
    }
}

impl BatchTracker {
    fn run<T, F>(self: &Arc<Self>, chunks: Arc<Vec<Chunk>>, operation: F) -> Result<Vec<T>, OpError>
    where
        T: Send + 'static,
        F: Fn(&Arc<Self>, &Chunk) -> Result<T, OpError> + Send + Sync + 'static,
    {
        if chunks.len() == 1 {
            return operation(self, &chunks[0]).map(|one| vec![one]);
        }
        let jobs = chunks.len().min(MAX_DATA_IO_WORKERS);
        let batch = Arc::new(ChunkBatch::new(chunks.len(), jobs));
        let operation = Arc::new(operation);
        for _ in 0..jobs {
            let job = Arc::clone(&batch);
            let chunks = Arc::clone(&chunks);
            let operation = Arc::clone(&operation);
            let tracker = Arc::clone(self);
            if !self.session.workers.execute(Box::new(move || {
                while let Some(index) = job.claim_next() {
                    if tracker.binding.retired.load(Ordering::Acquire) {
                        job.record_error(OpError::request(NetworkClientError::SessionUnavailable));
                        break;
                    }
                    match operation(&tracker, &chunks[index]) {
                        Ok(value) => {
                            job.state.lock().unwrap_or_else(|e| e.into_inner()).slots[index] =
                                Some(value)
                        }
                        Err(error) => job.record_error(error),
                    }
                }
                job.finish_job();
            })) {
                batch.record_error(OpError::request(NetworkClientError::SessionUnavailable));
                batch.finish_job();
            }
        }
        batch.wait()
    }

    fn request(
        self: &Arc<Self>,
        chunk: &Chunk,
        op_code: u8,
        body: &[u8],
    ) -> Result<Response, OpError> {
        let binding = &self.binding;
        let response = binding
            .connection
            .request(RequestSpec {
                op_code,
                session_id: binding.wire_session_id,
                body,
                priority: Priority::Normal,
                expected_session: ExpectedSession::Fixed(binding.wire_session_id),
                timeout: None,
                owner_id: binding.owner_id,
                observer: Some(self.clone()),
                session_observer: None,
                cancel: Some(&binding.retired),
                metadata: Some(RequestMetadata {
                    offset: chunk.offset,
                    length: chunk.len as u64,
                }),
            })
            .map_err(OpError::request)?;
        let status = response.status();
        if status == protocol::STATUS_OK {
            return Ok(response);
        }
        let name = if op_code == protocol::OP_READ_AT {
            "read_at"
        } else {
            "write_at"
        };
        Err(OpError {
            error: protocol::status_error(status, name),
            corruption: !protocol::status_error_is_business(status),
        })
    }

    fn read(self: &Arc<Self>, chunk: &Chunk) -> Result<Vec<u8>, OpError> {
        let body = protocol::build_read_body(chunk.offset, chunk.len).map_err(OpError::request)?;
        let response = self.request(chunk, protocol::OP_READ_AT, &body)?;
        let Some((&compress, payload)) = response.body.split_first() else {
            return Err(OpError::corruption(NetworkClientError::Protocol(
                "read response body is empty".to_owned(),
            )));
        };
        codec::decode_payload(
            self.session.codec.as_ref(),
            self.version,
            compress,
            payload,
            chunk.len,
        )
        .map_err(OpError::corruption)
    }

    fn write(self: &Arc<Self>, chunk: &Chunk, data: &[u8]) -> Result<(), OpError> {
        let encoded = codec::encode_payload(
            self.session.codec.as_ref(),
            self.version,
            data,
            self.binding.connection.bandwidth_estimate_gbps(),
        )
        .map_err(OpError::request)?;
        let body = protocol::build_write_body(
            chunk.offset,
            data.len(),
            encoded.compress,
            &encoded.payload,
        )
        .map_err(OpError::request)?;
        let response = self.request(chunk, protocol::OP_WRITE_AT, &body)?;
        if !response.body.is_empty() {
            return Err(OpError::corruption(NetworkClientError::Protocol(
                "write response body must be empty".to_owned(),
            )));
        }
        Ok(())
    }

    fn fail(&self, failure: OpError) -> NetworkClientError {
        let binding = &self.binding;
        if failure.corruption {
            return self.session.invalidate_binding(
                binding,
                failure.error,
                SessionCloseReason::ProtocolError,
            );
        }
        if matches!(failure.error, NetworkClientError::SessionUnavailable)
            && binding.connection.is_alive()
        {
            self.session.recover_route_binding(binding);
        }
        failure.error
    }
}

impl SessionInner {
    fn split_chunks(offset: u64, length: usize) -> Result<Arc<Vec<Chunk>>, NetworkClientError> {
        offset
            .checked_add(length as u64)
            .ok_or(NetworkClientError::InvalidArgument("offset"))?;
        Ok(Arc::new(
            (0..length)
                .step_by(MAX_DATA_PLANE_RAW_BYTES)
                .map(|output_offset| Chunk {
                    output_offset,
                    offset: offset + output_offset as u64,
                    len: (length - output_offset).min(MAX_DATA_PLANE_RAW_BYTES),
                })
                .collect(),
        ))
    }

    pub(crate) fn read_at(
        self: &Arc<Self>,
        offset: u64,
        buffer: &mut [u8],
    ) -> Result<(), NetworkClientError> {
        if buffer.is_empty() {
            return Ok(());
        }
        let chunks = Self::split_chunks(offset, buffer.len())?;
        loop {
            let tracker = self.acquire_data(chunks.len())?;
            let failure = match tracker.run(Arc::clone(&chunks), BatchTracker::read) {
                Ok(results) => {
                    for (chunk, bytes) in chunks.iter().zip(results) {
                        buffer[chunk.output_offset..chunk.output_offset + chunk.len]
                            .copy_from_slice(&bytes);
                    }
                    return Ok(());
                }
                Err(failure) => failure,
            };
            let corrupted = failure.corruption;
            let error = tracker.fail(failure);
            if corrupted || !self.reconnect.is_auto() {
                return Err(error);
            }
            match &error {
                NetworkClientError::SessionUnavailable => {}
                NetworkClientError::Transport(_) if !tracker.binding.connection.is_alive() => {
                    self.handle_connection_loss(tracker.binding.generation, None);
                }
                _ => return Err(error),
            }
            // Drop the old batch before re-entering admission on the next iteration.
        }
    }

    /// Never replay a write whose result was not confirmed.
    pub(crate) fn write_at(
        self: &Arc<Self>,
        offset: u64,
        data: &[u8],
    ) -> Result<(), NetworkClientError> {
        if data.is_empty() {
            return Ok(());
        }
        let chunks = Self::split_chunks(offset, data.len())?;
        let tracker = self.acquire_data(chunks.len())?;
        let result = if chunks.len() == 1 {
            tracker.write(&chunks[0], data)
        } else {
            let data = data.to_vec();
            tracker
                .run(chunks, move |tracker, chunk| {
                    tracker.write(
                        chunk,
                        &data[chunk.output_offset..chunk.output_offset + chunk.len],
                    )
                })
                .map(|_| ())
        };
        result.map_err(|failure| tracker.fail(failure))
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::Barrier;

    #[test]
    fn chunk_batch_gate_stops_claims_after_first_error() {
        let batch = ChunkBatch::<()>::new(16, 2);
        assert_eq!(batch.claim_next(), Some(0));
        batch.record_error(OpError::request(NetworkClientError::SessionUnavailable));
        assert_eq!(batch.claim_next(), None);
        assert_eq!(batch.claim_next(), None);
    }

    #[test]
    fn chunk_batch_gate_serializes_claim_and_error() {
        let batch = Arc::new(ChunkBatch::<()>::new(16, 2));
        let barrier = Arc::new(Barrier::new(2));
        let worker_batch = Arc::clone(&batch);
        let worker_barrier = Arc::clone(&barrier);
        let worker = std::thread::spawn(move || {
            assert_eq!(worker_batch.claim_next(), Some(0));
            worker_barrier.wait();
            worker_barrier.wait();
            assert_eq!(worker_batch.claim_next(), None);
        });
        barrier.wait();
        batch.record_error(OpError::request(NetworkClientError::SessionUnavailable));
        barrier.wait();
        worker.join().unwrap();
    }
}
