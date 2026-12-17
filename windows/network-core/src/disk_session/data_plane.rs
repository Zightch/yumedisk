//! Read/write requests on top of the current session binding.

use std::sync::Mutex;

use crate::error::NetworkClientError;
use crate::protocol_client::MAX_DATA_PLANE_RAW_BYTES;
use crate::protocol_client::ReadAtRequest;
use crate::protocol_client::ReadAtResponse;
use crate::protocol_client::WriteAtRequest;

use super::DiskSession;
use super::map_request_error;

/// 一笔大于单帧的数据面请求要拆成多个 `MAX_DATA_PLANE_RAW_BYTES` 分片。
/// 分片互不重叠，串行发就是每片一个往返：1 MiB 是 16 个 64 KiB 帧，一次
/// 1 MiB 读就要等 16 个 RTT，顺序吞吐被钉在 `64 KiB / RTT`。同时保持
/// 这么多片在飞，只改变窗口深度，不改变请求语义。
const CHUNK_PIPELINE_DEPTH: usize = 8;

impl DiskSession {
    pub fn read_at(&self, offset: u64, buffer: &mut [u8]) -> Result<(), NetworkClientError> {
        self.ensure_usable()?;
        if buffer.is_empty() {
            return Ok(());
        }

        let chunk_len = MAX_DATA_PLANE_RAW_BYTES as usize;
        if buffer.len() <= chunk_len {
            return self.read_at_once(offset, buffer);
        }

        let mut chunks: Vec<(u64, &mut [u8])> =
            Vec::with_capacity(buffer.len().div_ceil(chunk_len));
        let mut chunk_offset = offset;
        for chunk in buffer.chunks_mut(chunk_len) {
            let len = chunk.len();
            chunks.push((chunk_offset, chunk));
            chunk_offset = chunk_offset
                .checked_add(len as u64)
                .ok_or(NetworkClientError::InvalidArgument("offset"))?;
        }

        run_chunks(chunks, |chunk_offset, chunk| {
            self.read_at_once(chunk_offset, chunk)
        })
    }

    pub(super) fn read_at_once(
        &self,
        offset: u64,
        buffer: &mut [u8],
    ) -> Result<(), NetworkClientError> {
        if buffer.is_empty() {
            return Ok(());
        }

        loop {
            let mut guard = self.io_gate.enter()?;
            let binding = self.current_binding()?;
            let request_id = binding.connection.allocate_request_id();
            // The session gate keeps this version valid through decode, even
            // if a concurrent close removes the binding from the connection.
            let compact_version = binding
                .connection
                .session_compact_version(binding.session_id)
                .unwrap_or(compact::VERSION_V1);
            let payload = ReadAtRequest {
                session_id: binding.session_id,
                offset,
                length: u32::try_from(buffer.len())
                    .map_err(|_| NetworkClientError::InvalidArgument("length"))?,
            }
            .encode_request(request_id)
            .map_err(NetworkClientError::Protocol)?;

            let pending = match binding.connection.send_request(payload) {
                Ok(pending) => pending,
                Err(error) if self.should_retry_after_disconnect(&binding, &error) => continue,
                Err(error) => return Err(error),
            };
            guard.submitted();
            let response_payload = match pending.recv() {
                Ok(response) => response,
                Err(error) if self.should_retry_after_disconnect(&binding, &error) => continue,
                Err(error) => return Err(error),
            };
            let decoded = if compact_version == compact::VERSION_RAW {
                ReadAtResponse::decode_response_for_version(
                    &response_payload,
                    request_id,
                    binding.session_id,
                    buffer.len() as u32,
                    compact_version,
                )
            } else {
                self.compact_context
                    .with_context(compact_version, |context| {
                        ReadAtResponse::decode_response_with_context(
                            &response_payload,
                            request_id,
                            binding.session_id,
                            buffer.len() as u32,
                            compact_version,
                            context,
                        )
                    })?
            };
            let response = match decoded.map_err(map_request_error(self)) {
                Ok(response) => response,
                Err(error) if self.should_retry_after_disconnect(&binding, &error) => continue,
                Err(error) => return Err(error),
            };
            buffer.copy_from_slice(&response.data);
            return Ok(());
        }
    }

    pub fn write_at(&self, offset: u64, data: &[u8]) -> Result<(), NetworkClientError> {
        self.ensure_usable()?;
        if data.is_empty() {
            return Ok(());
        }

        let chunk_len = MAX_DATA_PLANE_RAW_BYTES as usize;
        if data.len() <= chunk_len {
            return self.write_at_once(offset, data);
        }

        let mut chunks: Vec<(u64, &[u8])> = Vec::with_capacity(data.len().div_ceil(chunk_len));
        let mut chunk_offset = offset;
        for chunk in data.chunks(chunk_len) {
            let len = chunk.len();
            chunks.push((chunk_offset, chunk));
            chunk_offset = chunk_offset
                .checked_add(len as u64)
                .ok_or(NetworkClientError::InvalidArgument("offset"))?;
        }

        run_chunks(chunks, |chunk_offset, chunk| {
            self.write_at_once(chunk_offset, chunk)
        })
    }

    pub(super) fn write_at_once(&self, offset: u64, data: &[u8]) -> Result<(), NetworkClientError> {
        if data.is_empty() {
            return Ok(());
        }

        loop {
            let mut guard = self.io_gate.enter()?;
            let binding = self.current_binding()?;
            let request_id = binding.connection.allocate_request_id();
            let compact_version = binding
                .connection
                .session_compact_version(binding.session_id)
                .unwrap_or(compact::VERSION_V1);
            let request = WriteAtRequest {
                session_id: binding.session_id,
                offset,
                data: data.to_vec(),
            };
            let payload = if compact_version == compact::VERSION_RAW {
                request.encode_request_with_version(
                    request_id,
                    self.runtime_config.snapshot(),
                    compact_version,
                )
            } else {
                self.compact_context
                    .with_context(compact_version, |context| {
                        request.encode_request_with_context_and_bandwidth(
                            request_id,
                            self.runtime_config.snapshot(),
                            compact_version,
                            context,
                            binding.connection.bandwidth_gbps(),
                        )
                    })?
            }
            .map_err(NetworkClientError::Protocol)?;

            let pending = match binding.connection.send_request(payload) {
                Ok(pending) => pending,
                Err(error) if self.should_retry_after_disconnect(&binding, &error) => continue,
                Err(error) => return Err(error),
            };
            guard.submitted();
            let response_payload = match pending.recv() {
                Ok(response) => response,
                Err(error) if self.should_retry_after_disconnect(&binding, &error) => continue,
                Err(error) => return Err(error),
            };
            let response =
                WriteAtRequest::decode_response(&response_payload, request_id, binding.session_id)
                    .map_err(map_request_error(self));
            match response {
                Ok(()) => return Ok(()),
                Err(error) if self.should_retry_after_disconnect(&binding, &error) => continue,
                Err(error) => return Err(error),
            }
        }
    }
}

/// 让互不重叠的分片同时进入传输层。失败只记录第一条，其余分片不再取新的；
/// 已经在飞的分片各自结算，调用方看到的是首个错误。
fn run_chunks<T, F>(chunks: Vec<(u64, T)>, operation: F) -> Result<(), NetworkClientError>
where
    T: Send,
    F: Fn(u64, T) -> Result<(), NetworkClientError> + Sync,
{
    let workers = CHUNK_PIPELINE_DEPTH.min(chunks.len()).max(1);
    if workers == 1 {
        for (offset, chunk) in chunks {
            operation(offset, chunk)?;
        }
        return Ok(());
    }

    let queue = Mutex::new(chunks);
    let failure: Mutex<Option<NetworkClientError>> = Mutex::new(None);
    std::thread::scope(|scope| {
        for _ in 0..workers {
            scope.spawn(|| {
                loop {
                    if failure
                        .lock()
                        .expect("chunk failure mutex poisoned")
                        .is_some()
                    {
                        return;
                    }
                    let next = queue.lock().expect("chunk queue mutex poisoned").pop();
                    let Some((offset, chunk)) = next else {
                        return;
                    };
                    if let Err(error) = operation(offset, chunk) {
                        let mut slot = failure.lock().expect("chunk failure mutex poisoned");
                        if slot.is_none() {
                            *slot = Some(error);
                        }
                        return;
                    }
                }
            });
        }
    });

    match failure.into_inner().expect("chunk failure mutex poisoned") {
        Some(error) => Err(error),
        None => Ok(()),
    }
}
