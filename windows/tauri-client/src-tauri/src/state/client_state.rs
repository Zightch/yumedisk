use std::sync::Mutex;
use std::sync::atomic::{AtomicBool, Ordering};

use backend_rust::BackendContext;

use crate::state::browser_import_preview::{
    BrowserImportPreviewResolvedItemData, BrowserImportPreviewStackSnapshot,
    BrowserImportPreviewState, DismissBrowserImportPreviewError,
};
use crate::state::disk_catalog::DiskCatalogState;
use crate::state::network_client::NetworkClientState;

pub struct ClientState {
    pub backend: BackendContext,
    pub disk_catalog: Mutex<DiskCatalogState>,
    pub network_client: Mutex<NetworkClientState>,
    browser_import_preview: Mutex<BrowserImportPreviewState>,
    runtime_rescan_running: Mutex<bool>,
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
            runtime_rescan_running: Mutex::new(false),
            main_window_ready: AtomicBool::new(false),
            main_window_show_requested: AtomicBool::new(true),
            app_session_ready: AtomicBool::new(false),
            is_exiting: AtomicBool::new(false),
        }
    }
}

impl ClientState {
    pub fn try_begin_runtime_rescan(&self) -> bool {
        let mut running = self
            .runtime_rescan_running
            .lock()
            .expect("runtime rescan mutex should not be poisoned");
        if *running {
            return false;
        }

        *running = true;
        true
    }

    pub fn finish_runtime_rescan(&self) {
        let mut running = self
            .runtime_rescan_running
            .lock()
            .expect("runtime rescan mutex should not be poisoned");
        *running = false;
    }

    pub fn is_runtime_rescan_running(&self) -> bool {
        *self
            .runtime_rescan_running
            .lock()
            .expect("runtime rescan mutex should not be poisoned")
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

    pub fn insert_resolved_browser_import_preview(
        &self,
        activation_sequence: u64,
        preview: BrowserImportPreviewResolvedItemData,
    ) -> Option<BrowserImportPreviewStackSnapshot> {
        let mut state = self
            .browser_import_preview
            .lock()
            .expect("browser import preview mutex should not be poisoned");
        state.insert_resolved(activation_sequence, preview);
        if self.should_present_browser_import_previews() {
            return Some(state.snapshot());
        }
        None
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

    pub fn dismiss_browser_import_preview(
        &self,
        preview_id: u64,
    ) -> Result<BrowserImportPreviewStackSnapshot, DismissBrowserImportPreviewError> {
        let mut state = self
            .browser_import_preview
            .lock()
            .expect("browser import preview mutex should not be poisoned");
        state.dismiss_top(preview_id)?;
        if self.should_present_browser_import_previews() {
            return Ok(state.snapshot());
        }
        Ok(BrowserImportPreviewStackSnapshot::empty())
    }

    fn should_present_browser_import_previews(&self) -> bool {
        self.is_main_window_ready() && self.is_app_session_ready()
    }
}
