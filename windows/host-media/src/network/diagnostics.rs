use std::fmt;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::Ordering;
use std::sync::Arc;
use std::sync::Mutex;

use cache::Cache;
use cache::CacheDiagnosticHandle;
use cache::CacheError;
use network_core::DiskSession;
use network_core::NetworkClientError;
use network_core::SessionLifecycleState;

use super::cache_io::AlignedSession;

pub(super) fn diagnostic_error(status: byteio::Status) -> NetworkClientError {
    match status {
        byteio::Status::InvalidState => NetworkClientError::SessionUnavailable,
        byteio::Status::InvalidArgument | byteio::Status::OutOfRange => {
            NetworkClientError::InvalidIo("invalid range")
        }
        _ => NetworkClientError::IoFailed,
    }
}

/// Host-owned diagnostic sink for the network media data plane.
///
/// Hosts keep their YDDR dependency in their own crate and implement this trait
/// to register snapshot providers and record failures. `NoMediaDiagnostics`
/// keeps host tests and non-Windows builds free of diagnostic work.
pub trait MediaDiagnostics: Send + Sync + 'static {
    fn register_snapshot_providers(
        &self,
        session: DiskSession,
        cache: Option<CacheDiagnosticHandle>,
    ) -> Box<dyn Send + Sync>;

    fn record_cache_failure(
        &self,
        cache: CacheDiagnosticHandle,
        error: &CacheError,
        write: bool,
        offset: u64,
        length: usize,
    );

    fn record_network_io_failure(
        &self,
        session: &DiskSession,
        error: &NetworkClientError,
        write: bool,
        offset: u64,
        length: usize,
    );

    fn record_terminal_drop_decision(&self, error: &NetworkClientError);
}

/// Diagnostic sink used by tests and hosts without a diagnostic framework.
#[derive(Default)]
pub struct NoMediaDiagnostics;

impl MediaDiagnostics for NoMediaDiagnostics {
    fn register_snapshot_providers(
        &self,
        session: DiskSession,
        cache: Option<CacheDiagnosticHandle>,
    ) -> Box<dyn Send + Sync> {
        let _ = (session, cache);
        Box::new(())
    }

    fn record_cache_failure(
        &self,
        cache: CacheDiagnosticHandle,
        error: &CacheError,
        write: bool,
        offset: u64,
        length: usize,
    ) {
        let _ = (cache, error, write, offset, length);
    }

    fn record_network_io_failure(
        &self,
        session: &DiskSession,
        error: &NetworkClientError,
        write: bool,
        offset: u64,
        length: usize,
    ) {
        let _ = (session, error, write, offset, length);
    }

    fn record_terminal_drop_decision(&self, error: &NetworkClientError) {
        let _ = error;
    }
}

#[derive(Default)]
pub(super) struct InvalidationDispatch {
    handler: Mutex<Option<Arc<dyn Fn() + Send + Sync>>>,
    terminal_drop_recorded: AtomicBool,
}

impl fmt::Debug for InvalidationDispatch {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        formatter
            .debug_struct("InvalidationDispatch")
            .field(
                "has_handler",
                &self
                    .handler
                    .lock()
                    .expect("invalidation handler poisoned")
                    .is_some(),
            )
            .finish()
    }
}

impl InvalidationDispatch {
    pub(super) fn set(&self, handler: Arc<dyn Fn() + Send + Sync>) {
        *self.handler.lock().expect("invalidation handler poisoned") = Some(handler);
    }

    pub(super) fn record_failure(
        &self,
        session: &DiskSession,
        diagnostics: &dyn MediaDiagnostics,
        error: &NetworkClientError,
        write: bool,
        offset: u64,
        length: usize,
    ) {
        diagnostics.record_network_io_failure(session, error, write, offset, length);
        self.fire_if_terminal(session, error, diagnostics);
    }

    pub(super) fn fire_if_terminal(
        &self,
        session: &DiskSession,
        error: &NetworkClientError,
        diagnostics: &dyn MediaDiagnostics,
    ) {
        if !is_terminal_media_error(error) {
            return;
        }
        // An auto-reconnect session can transiently surface SessionUnavailable
        // while its replacement binding is being published. Only a confirmed
        // terminal session may invalidate the mounted media.
        if session.status().lifecycle != SessionLifecycleState::Terminal {
            return;
        }
        if self
            .terminal_drop_recorded
            .compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire)
            .is_ok()
        {
            diagnostics.record_terminal_drop_decision(error);
        }
        if let Some(handler) = self
            .handler
            .lock()
            .expect("invalidation handler poisoned")
            .as_ref()
            .cloned()
        {
            handler();
        }
    }
}

pub(super) fn record_cache_failure(
    cache: &Cache<AlignedSession>,
    diagnostics: &dyn MediaDiagnostics,
    error: &CacheError,
    write: bool,
    offset: u64,
    length: usize,
) {
    diagnostics.record_cache_failure(
        cache.diagnostic_handle(),
        error,
        write,
        offset,
        length,
    );
}

fn is_terminal_media_error(error: &NetworkClientError) -> bool {
    matches!(
        error,
        NetworkClientError::SessionUnavailable
            | NetworkClientError::Transport(_)
            | NetworkClientError::Protocol(_)
    )
}
