//! Standard ByteIO surface for a logical disk session.

use std::sync::Arc;

use byteio::{ByteIo, Status, validate_range};

use crate::{DiskSession, NetworkClientError, SessionLifecycleState};

fn map_network_status(error: NetworkClientError) -> Status {
    match error {
        NetworkClientError::InvalidArgument(_) => Status::InvalidArgument,
        NetworkClientError::InvalidState(_) => Status::InvalidState,
        NetworkClientError::SessionUnavailable => Status::InvalidState,
        NetworkClientError::UnauthorizedDisk { .. } => Status::InvalidState,
        NetworkClientError::InvalidIo(_) | NetworkClientError::IoFailed => Status::IoError,
        NetworkClientError::Transport(_)
        | NetworkClientError::Protocol(_)
        | NetworkClientError::Crypto(_)
        | NetworkClientError::OpenRejected
        | NetworkClientError::CompressionVersionMismatch => Status::IoError,
    }
}

impl ByteIo for DiskSession {
    fn size_bytes(&self) -> u64 {
        self.metadata().disk_size_bytes
    }

    fn read_at(&self, offset: u64, buffer: &mut [u8]) -> Result<(), Status> {
        validate_range(self.size_bytes(), offset, buffer.len() as u64)?;
        if buffer.is_empty() {
            return Ok(());
        }
        DiskSession::read_at(self, offset, buffer).map_err(|error| self.byteio_status(error))
    }

    fn write_at(&self, offset: u64, data: &[u8]) -> Result<(), Status> {
        self.check_write(offset, data.len() as u64)?;
        if data.is_empty() {
            return Ok(());
        }
        DiskSession::write_at(self, offset, data).map_err(|error| self.byteio_status(error))
    }

    fn fill_range(&self, offset: u64, length: u64, value: u8) -> Result<(), Status> {
        self.check_write(offset, length)?;
        if length == 0 {
            return Ok(());
        }
        self.fill_validated(offset, length, value)
    }

    /// The ZYDN data plane has no persistence barrier. Never turn a completed
    /// request into a claimed disk/remote flush.
    fn flush(&self) -> Result<(), Status> {
        match self.status().lifecycle {
            SessionLifecycleState::Closed | SessionLifecycleState::Terminal => {
                Err(Status::InvalidState)
            }
            _ => Err(Status::Unsupported),
        }
    }
}

impl DiskSession {
    fn check_write(&self, offset: u64, length: u64) -> Result<(), Status> {
        let metadata = self.metadata();
        validate_range(metadata.disk_size_bytes, offset, length)?;
        if length != 0 && metadata.read_only {
            return Err(Status::ReadOnly);
        }
        Ok(())
    }

    /// Map an I/O error after recording session-specific diagnostics.
    pub fn byteio_status(&self, error: NetworkClientError) -> Status {
        if matches!(
            self.status().lifecycle,
            SessionLifecycleState::Closed | SessionLifecycleState::Terminal
        ) {
            Status::InvalidState
        } else {
            map_network_status(error)
        }
    }

    /// Explicit entry returning a standard ByteIO capability for this session.
    pub fn byteio(&self) -> Arc<dyn ByteIo> {
        Arc::new(self.clone())
    }
}

#[cfg(all(test, feature = "test-support"))]
mod tests {
    use super::*;
    use crate::test_support::{MockGateway, MockGatewayConfig, TestCodec, test_runtime};
    use crate::{LogicalSessionId, ReconnectPolicy};
    use std::sync::Arc;

    #[test]
    fn disk_session_byteio_reads_writes_fills_and_reports_flush_unsupported() {
        let gateway =
            MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 4096, false)).unwrap();
        let runtime = test_runtime();
        let _lease = runtime.acquire_endpoint(gateway.server_url()).unwrap();
        let mut request = gateway.open_request(
            LogicalSessionId::new(5),
            Arc::new(TestCodec::new(vec![0, 1, 2, 3])),
        );
        request.reconnect = ReconnectPolicy::Disabled;
        let session = runtime.open_session(request).unwrap();
        let io = session.byteio();
        assert_eq!(io.size_bytes(), 4096);
        io.write_at(7, &[1, 2, 3, 4]).unwrap();
        assert_eq!(&gateway.data()[7..11], &[1, 2, 3, 4]);
        io.fill_range(20, 5, 0xA5).unwrap();
        assert_eq!(&gateway.data()[20..25], &[0xA5; 5]);
        let mut got = [0u8; 4];
        io.read_at(7, &mut got).unwrap();
        assert_eq!(got, [1, 2, 3, 4]);
        assert_eq!(io.flush(), Err(Status::Unsupported));
        assert_eq!(io.read_at(4096, &mut []), Ok(()));
        assert_eq!(io.write_at(4096, &[]), Ok(()));
        assert_eq!(io.read_at(4097, &mut []), Err(Status::OutOfRange));
        assert_eq!(io.write_at(4095, &[1, 2]), Err(Status::OutOfRange));
        session.close().unwrap();
        assert_eq!(io.flush(), Err(Status::InvalidState));
        runtime.close_all();
    }

    #[test]
    fn cloned_native_and_byteio_handles_share_whole_requests() {
        const N: usize = 2 * 65536 + 1;
        let gateway =
            MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", N as u64, false))
                .unwrap();
        let runtime = test_runtime();
        let session = runtime
            .open_session(
                gateway.open_request(LogicalSessionId::new(9), Arc::new(TestCodec::new(vec![0]))),
            )
            .unwrap();
        let io = session.byteio();
        let native = session.clone();
        let start = std::sync::Barrier::new(3);
        std::thread::scope(|scope| {
            scope.spawn(|| {
                start.wait();
                for _ in 0..8 {
                    io.fill_range(0, N as u64, 1).unwrap();
                }
            });
            scope.spawn(|| {
                let data = vec![2; N];
                start.wait();
                for _ in 0..8 {
                    native.write_at(0, &data).unwrap();
                }
            });
            let mut data = vec![0; N];
            start.wait();
            for _ in 0..16 {
                session.read_at(0, &mut data).unwrap();
                assert!(data.iter().all(|v| *v == data[0]));
            }
        });
        let data = gateway.data();
        assert!(matches!(data[0], 1 | 2) && data.iter().all(|v| *v == data[0]));
        session.close().unwrap();
        runtime.close_all();
    }

    #[test]
    fn disk_session_byteio_rejects_writes_for_read_only_session() {
        let gateway =
            MockGateway::start(MockGatewayConfig::new("ABCDEFGHIJKLMNOP", 4096, true)).unwrap();
        let runtime = test_runtime();
        let _lease = runtime.acquire_endpoint(gateway.server_url()).unwrap();
        let mut request =
            gateway.open_request(LogicalSessionId::new(6), Arc::new(TestCodec::new(vec![0])));
        request.reconnect = ReconnectPolicy::Disabled;
        let session = runtime.open_session(request).unwrap();
        let io = session.byteio();
        assert_eq!(io.write_at(0, &[1]), Err(Status::ReadOnly));
        assert_eq!(io.fill_range(0, 1, 1), Err(Status::ReadOnly));
        assert_eq!(io.write_at(4096, &[]), Ok(()));
        let mut buffer = [0u8; 8];
        io.read_at(0, &mut buffer).unwrap();
        session.close().unwrap();
        runtime.close_all();
    }
}
