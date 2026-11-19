use cache::CacheDiagnosticHandle;
use cache::CacheError;
use host_media::MediaDiagnostics;
use network_core::client::DiskSession;
use network_core::client::NetworkClientError;

pub use host_media::NetworkCacheDefaults;

/// YDDR sink for the rust-cli host. The shared media crate keeps the data plane;
/// this type only forwards product observation points to `crate::diagnostics`.
#[derive(Default)]
pub struct CliMediaDiagnostics;

impl MediaDiagnostics for CliMediaDiagnostics {
    fn register_snapshot_providers(
        &self,
        session: DiskSession,
        cache: Option<CacheDiagnosticHandle>,
    ) -> Box<dyn Send + Sync> {
        Box::new(crate::diagnostics::register_network_media_snapshot_providers(
            session, cache,
        ))
    }

    fn record_cache_failure(
        &self,
        cache: CacheDiagnosticHandle,
        error: &CacheError,
        write: bool,
        offset: u64,
        length: usize,
    ) {
        crate::diagnostics::record_cache_failure(cache, error, write, offset, length);
    }

    fn record_network_io_failure(
        &self,
        session: &DiskSession,
        error: &NetworkClientError,
        write: bool,
        offset: u64,
        length: usize,
    ) {
        crate::diagnostics::record_network_io_failure(session, error, write, offset, length);
    }

    fn record_terminal_drop_decision(&self, error: &NetworkClientError) {
        crate::diagnostics::record_terminal_drop_decision(error);
    }
}

pub type NetworkMedia = host_media::NetworkMedia<CliMediaDiagnostics>;
