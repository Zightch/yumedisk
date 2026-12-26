use std::sync::Arc;
use std::sync::Condvar;
use std::sync::Mutex;
use std::sync::atomic::{AtomicBool, Ordering};
use std::thread;
use std::time::Duration;

use img_host::ImgHost;

use crate::backend::session_slot::SessionSlot;

use crate::state::browser_import_preview::{
    BrowserImportPreviewStackSnapshot, BrowserImportPreviewState,
};
use crate::state::disk_catalog::DiskCatalogState;
use crate::state::network_client::NetworkClientState;

#[derive(Debug, Default)]
pub(crate) struct NetworkRecoveryCoordinator {
    state: Mutex<NetworkRecoveryCoordinatorState>,
    wake: Condvar,
}

#[derive(Debug, Default)]
struct NetworkRecoveryCoordinatorState {
    worker_started: bool,
    deferred_retry_invalid: bool,
    wake_revision: u64,
}

impl NetworkRecoveryCoordinator {
    pub(crate) fn wait(&self, observed_revision: u64, timeout: Duration) -> u64 {
        let state = self
            .state
            .lock()
            .expect("network recovery coordinator mutex should not be poisoned");
        if state.wake_revision != observed_revision {
            return state.wake_revision;
        }
        self.wake
            .wait_timeout(state, timeout)
            .expect("network recovery coordinator mutex should not be poisoned")
            .0
            .wake_revision
    }

    fn wake(&self) {
        let mut state = self
            .state
            .lock()
            .expect("network recovery coordinator mutex should not be poisoned");
        state.wake_revision = state.wake_revision.saturating_add(1).max(1);
        self.wake.notify_one();
    }
}

pub struct ClientState {
    pub backend: SessionSlot,
    pub img_host: ImgHost,
    pub disk_catalog: Mutex<DiskCatalogState>,
    pub network_client: Mutex<NetworkClientState>,
    pub(crate) browser_import_preview: Mutex<BrowserImportPreviewState>,
    network_recovery: Arc<NetworkRecoveryCoordinator>,
    pending_app_session_failure: Mutex<Option<String>>,
    pending_runtime_disks_changed: AtomicBool,
    main_window_ready: AtomicBool,
    main_window_show_requested: AtomicBool,
    app_session_ready: AtomicBool,
    initial_auto_mount_claimed: AtomicBool,
    is_exiting: AtomicBool,
}

impl Default for ClientState {
    fn default() -> Self {
        let backend = SessionSlot::new();
        let _appkernel_budget_probe = {
            let backend = backend.clone();
            crate::diagnostics::register_appkernel_budget_probe(move || backend.diagnostic_handle())
        };
        let img_host = ImgHost::load_from_exe_dir();
        for error in img_host.load_errors() {
            eprintln!("image format plugin load failed: {error}");
        }
        Self {
            backend,
            img_host,
            disk_catalog: Mutex::new(DiskCatalogState::default()),
            network_client: Mutex::new(NetworkClientState::default()),
            browser_import_preview: Mutex::new(BrowserImportPreviewState::default()),
            network_recovery: Arc::new(NetworkRecoveryCoordinator::default()),
            pending_app_session_failure: Mutex::new(None),
            pending_runtime_disks_changed: AtomicBool::new(false),
            main_window_ready: AtomicBool::new(false),
            main_window_show_requested: AtomicBool::new(true),
            app_session_ready: AtomicBool::new(false),
            initial_auto_mount_claimed: AtomicBool::new(false),
            is_exiting: AtomicBool::new(false),
        }
    }
}

impl ClientState {
    pub(crate) fn set_pending_app_session_failed(&self, status_text: String) {
        *self
            .pending_app_session_failure
            .lock()
            .expect("app session failure mutex should not be poisoned") = Some(status_text);
    }

    pub(crate) fn take_pending_app_session_failed(&self) -> Option<String> {
        self.pending_app_session_failure
            .lock()
            .expect("app session failure mutex should not be poisoned")
            .take()
    }

    pub(crate) fn set_pending_runtime_disks_changed(&self) {
        self.pending_runtime_disks_changed
            .store(true, Ordering::SeqCst);
    }

    pub(crate) fn take_pending_runtime_disks_changed(&self) -> bool {
        self.pending_runtime_disks_changed
            .swap(false, Ordering::SeqCst)
    }

    pub(crate) fn start_network_recovery_worker(&self, app: tauri::AppHandle) {
        let should_start = {
            let mut state = self
                .network_recovery
                .state
                .lock()
                .expect("network recovery coordinator mutex should not be poisoned");
            if state.worker_started {
                false
            } else {
                state.worker_started = true;
                true
            }
        };
        if !should_start {
            return;
        }

        let worker_state = Arc::clone(&self.network_recovery);
        thread::Builder::new()
            .name("yumedisk-network-recovery".to_string())
            .spawn(move || crate::network::recovery::run_worker(app, worker_state))
            .expect("network recovery worker should start");
    }

    pub(crate) fn wake_network_recovery(&self) {
        self.network_recovery.wake();
    }

    pub(crate) fn defer_retry_invalid_network_disks(&self) {
        let mut state = self
            .network_recovery
            .state
            .lock()
            .expect("network recovery coordinator mutex should not be poisoned");
        state.deferred_retry_invalid = true;
    }

    pub(crate) fn take_deferred_retry_invalid_network_disks(&self) -> bool {
        let mut state = self
            .network_recovery
            .state
            .lock()
            .expect("network recovery coordinator mutex should not be poisoned");
        std::mem::take(&mut state.deferred_retry_invalid)
    }

    pub fn mark_main_window_ready(&self) {
        self.main_window_ready.store(true, Ordering::SeqCst);
    }

    pub fn is_main_window_ready(&self) -> bool {
        self.main_window_ready.load(Ordering::SeqCst)
    }

    pub fn request_main_window_show(&self) {
        self.main_window_show_requested
            .store(true, Ordering::SeqCst);
    }

    pub fn take_main_window_show_request(&self) -> bool {
        self.main_window_show_requested
            .swap(false, Ordering::SeqCst)
    }

    pub fn mark_exiting(&self) {
        self.is_exiting.store(true, Ordering::SeqCst);
        self.network_recovery.wake();
    }

    pub fn shutdown_network(&self) {
        let shutdown = self
            .network_client
            .lock()
            .expect("network client mutex should not be poisoned")
            .shutdown();
        shutdown.execute();
    }

    pub fn is_exiting(&self) -> bool {
        self.is_exiting.load(Ordering::SeqCst)
    }

    pub fn mark_app_session_ready(&self) {
        self.app_session_ready.store(true, Ordering::SeqCst);
    }

    pub fn is_app_session_ready(&self) -> bool {
        self.app_session_ready.load(Ordering::SeqCst)
    }

    /// 首次 app session ready 只允许触发一次自动挂载。
    pub fn claim_initial_auto_mount(&self) -> bool {
        !self.initial_auto_mount_claimed.swap(true, Ordering::SeqCst)
    }

    pub fn reserve_browser_import_activation_sequence(&self) -> u64 {
        self.browser_import_preview
            .lock()
            .expect("browser import preview mutex should not be poisoned")
            .reserve_activation_sequence()
    }

    pub fn visible_browser_import_preview_stack(&self) -> BrowserImportPreviewStackSnapshot {
        if !self.should_present_browser_import_previews() {
            return BrowserImportPreviewStackSnapshot::empty();
        }

        self.browser_import_preview
            .lock()
            .expect("browser import preview mutex should not be poisoned")
            .snapshot()
    }

    fn should_present_browser_import_previews(&self) -> bool {
        self.is_main_window_ready() && self.is_app_session_ready()
    }
}

#[cfg(test)]
mod tests {
    use std::time::Duration;
    use std::time::Instant;

    use super::ClientState;
    use super::NetworkRecoveryCoordinator;

    #[test]
    fn deferred_retry_is_consumed_once() {
        let state = ClientState::default();
        state.defer_retry_invalid_network_disks();
        assert!(state.take_deferred_retry_invalid_network_disks());
        assert!(!state.take_deferred_retry_invalid_network_disks());
    }

    #[test]
    fn recovery_wake_before_wait_is_not_lost() {
        let coordinator = NetworkRecoveryCoordinator::default();
        coordinator.wake();

        let started = Instant::now();
        let revision = coordinator.wait(0, Duration::from_secs(1));

        assert_eq!(revision, 1);
        assert!(started.elapsed() < Duration::from_millis(100));
    }
}
