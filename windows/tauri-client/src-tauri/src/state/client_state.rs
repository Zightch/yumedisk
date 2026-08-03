use std::path::PathBuf;
use std::sync::Mutex;
use std::sync::atomic::{AtomicBool, Ordering};

use backend_rust::BackendContext;

use crate::state::browser_import_preview::{
    BrowserImportPreviewStackSnapshot, BrowserImportPreviewState,
};
use crate::state::disk_catalog::DiskCatalogState;
use crate::state::network_client::NetworkClientState;

#[derive(Clone)]
pub(crate) struct RuntimeRescanJoinHandle {
    run_id: u64,
}

impl RuntimeRescanJoinHandle {
    pub(crate) fn run_id(&self) -> u64 {
        self.run_id
    }
}

#[derive(Default)]
struct RuntimeRescanCoordinator {
    next_run_id: u64,
    last_completed_run_id: u64,
    active_run_id: Option<u64>,
}

pub struct ClientState {
    pub backend: BackendContext,
    pub disk_catalog: Mutex<DiskCatalogState>,
    pub network_client: Mutex<NetworkClientState>,
    pub(crate) browser_import_preview: Mutex<BrowserImportPreviewState>,
    runtime_rescan: Mutex<RuntimeRescanCoordinator>,
    main_window_ready: AtomicBool,
    main_window_show_requested: AtomicBool,
    app_session_ready: AtomicBool,
    is_exiting: AtomicBool,
}

impl Default for ClientState {
    fn default() -> Self {
        Self {
            backend: BackendContext::new(),
            disk_catalog: Mutex::new(DiskCatalogState::default()),
            network_client: Mutex::new(NetworkClientState::default()),
            browser_import_preview: Mutex::new(BrowserImportPreviewState::default()),
            runtime_rescan: Mutex::new(RuntimeRescanCoordinator::default()),
            main_window_ready: AtomicBool::new(false),
            main_window_show_requested: AtomicBool::new(true),
            app_session_ready: AtomicBool::new(false),
            is_exiting: AtomicBool::new(false),
        }
    }
}

impl ClientState {
    pub(crate) fn with_network_trace_directory(trace_directory: Option<PathBuf>) -> Self {
        let mut state = Self::default();
        state.network_client =
            Mutex::new(NetworkClientState::with_trace_directory(trace_directory));
        state
    }

    pub fn begin_or_join_runtime_rescan(&self) -> (bool, RuntimeRescanJoinHandle) {
        let mut coordinator = self
            .runtime_rescan
            .lock()
            .expect("runtime rescan mutex should not be poisoned");
        if let Some(run_id) = coordinator.active_run_id {
            return (false, RuntimeRescanJoinHandle { run_id });
        }

        coordinator.next_run_id += 1;
        let run_id = coordinator.next_run_id;
        coordinator.active_run_id = Some(run_id);
        (true, RuntimeRescanJoinHandle { run_id })
    }

    pub fn finish_runtime_rescan(&self, handle: &RuntimeRescanJoinHandle) {
        {
            let mut coordinator = self
                .runtime_rescan
                .lock()
                .expect("runtime rescan mutex should not be poisoned");
            coordinator.last_completed_run_id = handle.run_id;
            if coordinator.active_run_id == Some(handle.run_id) {
                coordinator.active_run_id = None;
            }
        }
    }

    pub fn is_runtime_rescan_running(&self) -> bool {
        self.runtime_rescan
            .lock()
            .expect("runtime rescan mutex should not be poisoned")
            .active_run_id
            .is_some()
    }

    pub fn last_completed_runtime_rescan_run_id(&self) -> u64 {
        self.runtime_rescan
            .lock()
            .expect("runtime rescan mutex should not be poisoned")
            .last_completed_run_id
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
    use super::ClientState;

    #[test]
    fn runtime_rescan_joiners_share_active_run_id() {
        let state = ClientState::default();

        let (started_first, first_handle) = state.begin_or_join_runtime_rescan();
        let (started_second, second_handle) = state.begin_or_join_runtime_rescan();

        assert!(started_first);
        assert!(!started_second);
        assert_eq!(first_handle.run_id(), second_handle.run_id());
        assert!(state.is_runtime_rescan_running());

        state.finish_runtime_rescan(&first_handle);

        assert!(!state.is_runtime_rescan_running());
        assert_eq!(
            state.last_completed_runtime_rescan_run_id(),
            first_handle.run_id()
        );
    }

    #[test]
    fn runtime_rescan_assigns_a_new_run_id_after_completion() {
        let state = ClientState::default();

        let (_, first_handle) = state.begin_or_join_runtime_rescan();
        state.finish_runtime_rescan(&first_handle);

        let (started_second, second_handle) = state.begin_or_join_runtime_rescan();

        assert!(started_second);
        assert!(second_handle.run_id() > first_handle.run_id());

        state.finish_runtime_rescan(&second_handle);
        assert!(!state.is_runtime_rescan_running());
    }
}
