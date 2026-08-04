use std::path::Path;
use std::sync::Arc;
use std::sync::Mutex;
use std::time::Instant;

use super::abi::NativeHost;
use super::abi::NativeSessionConfig;
use super::abi::NativeStatus;
use super::abi::RESULT_OK;
use super::abi::STATE_FAILED;
use super::abi::STATE_INITIALIZED;
use super::abi::STATE_RUNNING;
use super::abi::STATE_SHUTDOWN;
use super::abi::STATE_STOPPING;
use super::abi::STATE_UNINITIALIZED;
use super::abi::result_name;
use super::bridge::BridgeState;
use super::bridge::record_event_callback;
use super::loader::LoadedWinApi;
use crate::AbiVersion;
use crate::DiagnosticProvider;
use crate::ProviderError;
use crate::ProviderSession;

pub use super::loader::WinApiLoadError;

pub struct WinApiObserver {
    native: LoadedWinApi,
    bridge: &'static BridgeState,
    lifecycle: Mutex<()>,
}

impl WinApiObserver {
    pub fn load(path: impl AsRef<Path>) -> Result<Arc<Self>, WinApiLoadError> {
        let mut native = LoadedWinApi::open(path.as_ref())?;
        let bridge = BridgeState::leaked();
        let host = NativeHost::new(bridge.context_ptr(), record_event_callback);
        native.initialize(&host)?;
        Ok(Arc::new(Self {
            native,
            bridge,
            lifecycle: Mutex::new(()),
        }))
    }

    pub fn status(&self) -> Result<WinApiObserverStatus, ProviderError> {
        let mut status = NativeStatus::empty();
        // SAFETY: the export was validated at load time and status is writable for this call.
        let result = unsafe { (self.native.exports.query_status)(&mut status) };
        if result != RESULT_OK {
            return Err(native_provider_error("query_status", result, None));
        }
        Ok(WinApiObserverStatus::from_native(status))
    }

    pub fn module_handle(&self) -> usize {
        self.native.module()
    }

    fn start_native(&self, session: ProviderSession) -> Result<(), ProviderError> {
        self.bridge
            .start(session.clone())
            .map_err(ProviderError::new)?;
        let config = NativeSessionConfig::new(session.info().generation, session.info().session_id);
        // SAFETY: the export was validated and config is readable for this call.
        let result = unsafe { (self.native.exports.start_session)(&config) };
        if result == RESULT_OK {
            Ok(())
        } else {
            self.bridge.stop();
            Err(native_provider_error("start_session", result, None))
        }
    }

    fn stop_native(&self, deadline: Instant) -> Result<(), ProviderError> {
        let timeout_ms = remaining_milliseconds(deadline)?;
        // SAFETY: the export was validated at load time.
        let result = unsafe { (self.native.exports.stop_session)(timeout_ms) };
        if result != RESULT_OK {
            return Err(native_provider_error("stop_session", result, None));
        }
        self.bridge.stop();
        Ok(())
    }

    fn shutdown_native(&self, deadline: Instant) -> Result<(), ProviderError> {
        let timeout_ms = remaining_milliseconds(deadline)?;
        // SAFETY: the export was validated at load time.
        let result = unsafe { (self.native.exports.shutdown)(timeout_ms) };
        if result != RESULT_OK {
            return Err(native_provider_error("shutdown", result, None));
        }
        self.bridge.stop();
        Ok(())
    }
}

impl DiagnosticProvider for WinApiObserver {
    fn name(&self) -> &'static str {
        "winapi"
    }

    fn start(&self, session: ProviderSession, _deadline: Instant) -> Result<(), ProviderError> {
        let _guard = self
            .lifecycle
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        self.start_native(session)
    }

    fn stop(&self, deadline: Instant) -> Result<(), ProviderError> {
        let _guard = self
            .lifecycle
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        self.stop_native(deadline)
    }

    fn shutdown(&self, deadline: Instant) -> Result<(), ProviderError> {
        let _guard = self
            .lifecycle
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        self.shutdown_native(deadline)
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct WinApiObserverStatus {
    pub abi: AbiVersion,
    pub state: WinApiObserverState,
    pub last_result: u32,
    pub system_error: u32,
    pub session_generation: u64,
    pub events_emitted: u64,
    pub dropped_ring: u64,
    pub dropped_host: u64,
    pub dropped_pending: u64,
    pub hook_count: u32,
    pub module_count: u32,
    pub ring_capacity: u32,
    pub ring_depth: u32,
    pub pending_depth: u32,
    pub in_flight_hooks: u32,
}

impl WinApiObserverStatus {
    fn from_native(status: NativeStatus) -> Self {
        Self {
            abi: status.abi,
            state: WinApiObserverState::from_raw(status.state),
            last_result: status.last_result,
            system_error: status.system_error,
            session_generation: status.session_generation,
            events_emitted: status.events_emitted,
            dropped_ring: status.dropped_ring,
            dropped_host: status.dropped_host,
            dropped_pending: status.dropped_pending,
            hook_count: status.hook_count,
            module_count: status.module_count,
            ring_capacity: status.ring_capacity,
            ring_depth: status.ring_depth,
            pending_depth: status.pending_depth,
            in_flight_hooks: status.in_flight_hooks,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum WinApiObserverState {
    Uninitialized,
    Initialized,
    Running,
    Stopping,
    Shutdown,
    Failed,
    Unknown(u32),
}

impl WinApiObserverState {
    const fn from_raw(state: u32) -> Self {
        match state {
            STATE_UNINITIALIZED => Self::Uninitialized,
            STATE_INITIALIZED => Self::Initialized,
            STATE_RUNNING => Self::Running,
            STATE_STOPPING => Self::Stopping,
            STATE_SHUTDOWN => Self::Shutdown,
            STATE_FAILED => Self::Failed,
            state => Self::Unknown(state),
        }
    }
}

fn remaining_milliseconds(deadline: Instant) -> Result<u32, ProviderError> {
    let now = Instant::now();
    if now >= deadline {
        return Err(ProviderError::new(
            "WinAPI observer lifecycle deadline expired",
        ));
    }
    let milliseconds = deadline.saturating_duration_since(now).as_millis().max(1);
    Ok(u32::try_from(milliseconds).unwrap_or(u32::MAX))
}

fn native_provider_error(
    operation: &'static str,
    result: u32,
    system_error: Option<u32>,
) -> ProviderError {
    match system_error {
        Some(system_error) => ProviderError::new(format!(
            "WinAPI observer {operation} failed: native result={result} ({}), Windows error={system_error}",
            result_name(result)
        )),
        None => ProviderError::new(format!(
            "WinAPI observer {operation} failed with native result {result} ({})",
            result_name(result)
        )),
    }
}
