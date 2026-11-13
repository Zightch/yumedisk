//! Read/write requests on top of the current session binding.

use crate::error::NetworkClientError;
use crate::protocol_client::MAX_DATA_PLANE_RAW_BYTES;
use crate::protocol_client::ReadAtRequest;
use crate::protocol_client::ReadAtResponse;
use crate::protocol_client::WriteAtRequest;

use super::DiskSession;
use super::map_request_error;

impl DiskSession {
    pub fn read_at(&self, offset: u64, buffer: &mut [u8]) -> Result<(), NetworkClientError> {
        self.ensure_usable()?;
        if buffer.is_empty() {
            return Ok(());
        }

        let mut remaining = buffer;
        let mut chunk_offset = offset;
        while !remaining.is_empty() {
            let chunk_len = remaining.len().min(MAX_DATA_PLANE_RAW_BYTES as usize);
            let (chunk, rest) = remaining.split_at_mut(chunk_len);
            self.read_at_once(chunk_offset, chunk)?;
            chunk_offset = chunk_offset
                .checked_add(chunk_len as u64)
                .ok_or(NetworkClientError::InvalidArgument("offset"))?;
            remaining = rest;
        }
        Ok(())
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
            let binding = self.current_binding()?;
            let request_id = binding.connection.allocate_request_id();
            let guard = self.io_gate.enter()?;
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
            drop(guard);
            let response_payload = match pending.recv() {
                Ok(response) => response,
                Err(error) if self.should_retry_after_disconnect(&binding, &error) => continue,
                Err(error) => return Err(error),
            };
            let compact_version = binding
                .connection
                .session_compact_version(binding.session_id)
                .unwrap_or(compact::VERSION_V1);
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

        let mut remaining = data;
        let mut chunk_offset = offset;
        while !remaining.is_empty() {
            let chunk_len = remaining.len().min(MAX_DATA_PLANE_RAW_BYTES as usize);
            let (chunk, rest) = remaining.split_at(chunk_len);
            self.write_at_once(chunk_offset, chunk)?;
            chunk_offset = chunk_offset
                .checked_add(chunk_len as u64)
                .ok_or(NetworkClientError::InvalidArgument("offset"))?;
            remaining = rest;
        }
        Ok(())
    }

    pub(super) fn write_at_once(&self, offset: u64, data: &[u8]) -> Result<(), NetworkClientError> {
        if data.is_empty() {
            return Ok(());
        }

        loop {
            let binding = self.current_binding()?;
            let request_id = binding.connection.allocate_request_id();
            let guard = self.io_gate.enter()?;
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
            drop(guard);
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
