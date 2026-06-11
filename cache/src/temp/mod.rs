mod backend;
mod file;
mod memory;

use std::path::{Path, PathBuf};

use backend::TempBackend;

use crate::CacheError;
use crate::config::TempBackendKind;
#[cfg(any(test, feature = "test-hooks"))]
use crate::test_support::{
    TempFailureController, TempFaultOperation, TempIoLogEntry, TempIoOperation, TempIoRecorder,
    TempIoStats,
};
#[cfg(not(any(test, feature = "test-hooks")))]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum TempFaultOperation {
    Write,
    Read,
    Delete,
}

#[derive(Debug, Clone)]
pub(crate) struct TempStore {
    backend: TempBackend,
    #[cfg(any(test, feature = "test-hooks"))]
    failures: TempFailureController,
    #[cfg(any(test, feature = "test-hooks"))]
    stats: TempIoRecorder,
}

impl TempStore {
    pub(crate) fn new(kind: TempBackendKind, root: PathBuf) -> Self {
        Self {
            backend: TempBackend::new(kind, root),
            #[cfg(any(test, feature = "test-hooks"))]
            failures: TempFailureController::default(),
            #[cfg(any(test, feature = "test-hooks"))]
            stats: TempIoRecorder::default(),
        }
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub(crate) fn with_failures(mut self, failures: TempFailureController) -> Self {
        self.failures = failures;
        self
    }

    pub(crate) fn path_for_block(&self, block_index: u64) -> PathBuf {
        self.backend
            .root()
            .join(format!("block-{block_index}.temp"))
    }

    pub(crate) fn write_block(&self, block_index: u64, data: &[u8]) -> Result<(), CacheError> {
        let result = (|| {
            let path = self.path_for_block(block_index);
            self.inject_failure(
                TempFaultOperation::Write,
                block_index,
                &path,
                "write temp file",
            )?;
            self.backend.write_block(block_index, data)
        })();
        #[cfg(any(test, feature = "test-hooks"))]
        self.stats
            .record(TempIoOperation::Write, block_index, data.len(), &result);
        result
    }

    pub(crate) fn read_block(&self, block_index: u64, buffer: &mut [u8]) -> Result<(), CacheError> {
        let result = (|| {
            let path = self.path_for_block(block_index);
            self.inject_failure(
                TempFaultOperation::Read,
                block_index,
                &path,
                "read temp file",
            )?;
            self.backend.read_block(block_index, buffer)
        })();
        #[cfg(any(test, feature = "test-hooks"))]
        self.stats
            .record(TempIoOperation::Read, block_index, buffer.len(), &result);
        result
    }

    pub(crate) fn remove_block(&self, block_index: u64) -> Result<(), CacheError> {
        let result = (|| {
            let path = self.path_for_block(block_index);
            self.inject_failure(
                TempFaultOperation::Delete,
                block_index,
                &path,
                "remove temp file",
            )?;
            self.backend.remove_block(block_index)
        })();
        #[cfg(any(test, feature = "test-hooks"))]
        self.stats
            .record(TempIoOperation::Delete, block_index, 0, &result);
        result
    }

    #[cfg(any(test, feature = "test-hooks"))]
    fn inject_failure(
        &self,
        operation: TempFaultOperation,
        block_index: u64,
        path: &Path,
        label: &'static str,
    ) -> Result<(), CacheError> {
        match self.failures.maybe_fail(operation, block_index) {
            Some(kind) => Err(CacheError::TempIo {
                operation: label,
                path: path.to_path_buf(),
                kind,
            }),
            None => Ok(()),
        }
    }

    #[cfg(not(any(test, feature = "test-hooks")))]
    fn inject_failure(
        &self,
        _operation: TempFaultOperation,
        _block_index: u64,
        _path: &Path,
        _label: &'static str,
    ) -> Result<(), CacheError> {
        Ok(())
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub(crate) fn take_io_log(&self) -> Vec<TempIoLogEntry> {
        self.stats.take_log()
    }

    #[cfg(any(test, feature = "test-hooks"))]
    pub(crate) fn io_stats_snapshot(&self) -> TempIoStats {
        self.stats.stats_snapshot()
    }
}

#[cfg(test)]
mod tests {
    use std::io::ErrorKind;

    use super::TempStore;
    use crate::CacheError;
    use crate::config::TempBackendKind;
    use crate::test_support::{TempFailureController, TempFaultOperation, TestTempDir};

    #[test]
    fn file_backend_write_failure_is_injected_once_then_recovers() {
        let dir = TestTempDir::with_prefix("cache-temp-write-fault");
        let failures = TempFailureController::new();
        failures.fail_once(
            TempFaultOperation::Write,
            Some(0),
            ErrorKind::PermissionDenied,
        );
        let store =
            TempStore::new(TempBackendKind::File, dir.path().to_path_buf()).with_failures(failures);

        let error = store.write_block(0, &[7u8; 32]).unwrap_err();
        assert_eq!(
            error,
            CacheError::TempIo {
                operation: "write temp file",
                path: store.path_for_block(0),
                kind: ErrorKind::PermissionDenied,
            }
        );
        assert!(!store.path_for_block(0).exists());

        store.write_block(0, &[8u8; 32]).unwrap();
        assert!(store.path_for_block(0).exists());
    }

    #[test]
    fn memory_backend_roundtrip_works() {
        let dir = TestTempDir::with_prefix("cache-temp-memory");
        let store = TempStore::new(TempBackendKind::Memory, dir.path().to_path_buf());
        let data = [9u8; 32];
        let mut buffer = [0u8; 32];

        store.write_block(0, &data).unwrap();
        store.read_block(0, &mut buffer).unwrap();
        assert_eq!(buffer, data);
        store.remove_block(0).unwrap();
    }

    #[test]
    fn read_failure_persistent_rule_can_be_cleared() {
        let dir = TestTempDir::with_prefix("cache-temp-read-fault");
        let failures = TempFailureController::new();
        let rule_id =
            failures.fail_persistently(TempFaultOperation::Read, Some(0), ErrorKind::Interrupted);
        let store = TempStore::new(TempBackendKind::File, dir.path().to_path_buf())
            .with_failures(failures.clone());
        let data = [9u8; 32];
        let mut buffer = [0u8; 32];

        store.write_block(0, &data).unwrap();
        let error = store.read_block(0, &mut buffer).unwrap_err();

        assert_eq!(
            error,
            CacheError::TempIo {
                operation: "read temp file",
                path: store.path_for_block(0),
                kind: ErrorKind::Interrupted,
            }
        );
        assert_eq!(buffer, [0u8; 32]);

        assert!(failures.clear_rule(rule_id));
        store.read_block(0, &mut buffer).unwrap();
        assert_eq!(buffer, data);
    }

    #[test]
    fn delete_failure_keeps_file_until_rule_is_cleared() {
        let dir = TestTempDir::with_prefix("cache-temp-delete-fault");
        let failures = TempFailureController::new();
        let rule_id = failures.fail_persistently(
            TempFaultOperation::Delete,
            Some(0),
            ErrorKind::PermissionDenied,
        );
        let store = TempStore::new(TempBackendKind::File, dir.path().to_path_buf())
            .with_failures(failures.clone());

        store.write_block(0, &[5u8; 32]).unwrap();
        let error = store.remove_block(0).unwrap_err();

        assert_eq!(
            error,
            CacheError::TempIo {
                operation: "remove temp file",
                path: store.path_for_block(0),
                kind: ErrorKind::PermissionDenied,
            }
        );
        assert!(store.path_for_block(0).exists());

        assert!(failures.clear_rule(rule_id));
        store.remove_block(0).unwrap();
        assert!(!store.path_for_block(0).exists());
    }
}
