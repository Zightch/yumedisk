use super::super::state::CacheRuntimeState;
use crate::CacheError;

pub(super) fn finish_remote_load_success(
    state: &mut CacheRuntimeState,
    block_index: u64,
    loaded_block: Vec<u8>,
) -> Result<(), CacheError> {
    state.resident.finish_remote_load(block_index, loaded_block)
}

/// 远端整块读失败时撤销占位块，否则后续读会永远停在 `LoadingRemote`。
pub(super) fn finish_remote_load_failure(
    state: &mut CacheRuntimeState,
    block_index: u64,
) -> Result<(), CacheError> {
    state.resident.abort_remote_load(block_index)
}
