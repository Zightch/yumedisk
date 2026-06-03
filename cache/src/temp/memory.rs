use std::collections::HashMap;
use std::path::PathBuf;
use std::sync::{Arc, Mutex};

use crate::CacheError;

#[derive(Debug, Clone)]
pub(super) struct MemoryTempBackend {
    root: PathBuf,
    blocks: Arc<Mutex<HashMap<u64, Vec<u8>>>>,
}

impl MemoryTempBackend {
    pub(super) fn new(root: PathBuf) -> Self {
        Self {
            root,
            blocks: Arc::new(Mutex::new(HashMap::new())),
        }
    }

    pub(super) fn root(&self) -> &PathBuf {
        &self.root
    }

    pub(super) fn write_block(&self, block_index: u64, data: &[u8]) -> Result<(), CacheError> {
        self.blocks.lock().unwrap().insert(block_index, data.to_vec());
        Ok(())
    }

    pub(super) fn read_block(&self, block_index: u64, buffer: &mut [u8]) -> Result<(), CacheError> {
        let blocks = self.blocks.lock().unwrap();
        let data = blocks
            .get(&block_index)
            .ok_or_else(|| CacheError::TempIo {
                operation: "read temp block from memory backend",
                path: self.root.join(format!("block-{block_index}.temp")),
                kind: std::io::ErrorKind::NotFound,
            })?;
        if data.len() != buffer.len() {
            return Err(CacheError::InvalidBlockDataLength {
                expected: buffer.len(),
                actual: data.len(),
            });
        }
        buffer.copy_from_slice(data);
        Ok(())
    }

    pub(super) fn remove_block(&self, block_index: u64) -> Result<(), CacheError> {
        self.blocks.lock().unwrap().remove(&block_index);
        Ok(())
    }
}
