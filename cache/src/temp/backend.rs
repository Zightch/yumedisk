use std::path::PathBuf;

use crate::config::TempBackendKind;

use super::file::FileTempBackend;
use super::memory::MemoryTempBackend;

#[derive(Debug, Clone)]
pub(super) enum TempBackend {
    File(FileTempBackend),
    Memory(MemoryTempBackend),
}

impl TempBackend {
    pub(super) fn new(kind: TempBackendKind, root: PathBuf) -> Self {
        match kind {
            TempBackendKind::File => Self::File(FileTempBackend::new(root)),
            TempBackendKind::Memory => Self::Memory(MemoryTempBackend::new(root)),
        }
    }

    pub(super) fn root(&self) -> &PathBuf {
        match self {
            Self::File(backend) => backend.root(),
            Self::Memory(backend) => backend.root(),
        }
    }

    pub(super) fn write_block(
        &self,
        block_index: u64,
        data: &[u8],
    ) -> Result<(), crate::CacheError> {
        match self {
            Self::File(backend) => backend.write_block(block_index, data),
            Self::Memory(backend) => backend.write_block(block_index, data),
        }
    }

    pub(super) fn read_block(
        &self,
        block_index: u64,
        buffer: &mut [u8],
    ) -> Result<(), crate::CacheError> {
        match self {
            Self::File(backend) => backend.read_block(block_index, buffer),
            Self::Memory(backend) => backend.read_block(block_index, buffer),
        }
    }

    pub(super) fn remove_block(&self, block_index: u64) -> Result<(), crate::CacheError> {
        match self {
            Self::File(backend) => backend.remove_block(block_index),
            Self::Memory(backend) => backend.remove_block(block_index),
        }
    }
}
