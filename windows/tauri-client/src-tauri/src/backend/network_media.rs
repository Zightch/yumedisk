/* The network media implementation lives in the shared host-media crate.
   This module keeps the existing `crate::backend::network_media` import path
   and supplies the YDDR diagnostic sink used by this host. */
pub use host_media::NetworkCacheDefaults;

#[cfg(target_os = "windows")]
#[derive(Default)]
pub struct TauriMediaDiagnostics;

#[cfg(target_os = "windows")]
impl host_media::MediaDiagnostics for TauriMediaDiagnostics {
    fn register_snapshot_providers(
        &self,
        session: network_core::client::DiskSession,
        cache: Option<cache::CacheDiagnosticHandle>,
    ) -> Box<dyn Send + Sync> {
        let registrations: crate::diagnostics::SnapshotRegistrations =
            crate::diagnostics::register_network_media_snapshot_providers(session, cache);
        Box::new(registrations)
    }

    fn record_cache_failure(
        &self,
        cache: cache::CacheDiagnosticHandle,
        error: &cache::CacheError,
        write: bool,
        offset: u64,
        length: usize,
    ) {
        crate::diagnostics::record_cache_failure(cache, error, write, offset, length);
    }

    fn record_network_io_failure(
        &self,
        session: &network_core::client::DiskSession,
        error: &network_core::client::NetworkClientError,
        write: bool,
        offset: u64,
        length: usize,
    ) {
        crate::diagnostics::record_network_io_failure(session, error, write, offset, length);
    }

    fn record_terminal_drop_decision(&self, error: &network_core::client::NetworkClientError) {
        crate::diagnostics::record_terminal_drop_decision(error);
    }
}

#[cfg(target_os = "windows")]
pub type NetworkMedia = host_media::NetworkMedia<TauriMediaDiagnostics>;

#[cfg(not(target_os = "windows"))]
pub type NetworkMedia = host_media::NetworkMedia<host_media::NoMediaDiagnostics>;
