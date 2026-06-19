use std::sync::Mutex;
use std::sync::atomic::{AtomicBool, Ordering};

use backend_rust::BackendContext;

use crate::state::disk_catalog::DiskCatalogState;
use crate::state::network_client::NetworkClientState;

pub struct ClientState {
    pub backend: BackendContext,
    pub disk_catalog: Mutex<DiskCatalogState>,
    pub network_client: Mutex<NetworkClientState>,
    runtime_rescan_running: Mutex<bool>,
    main_window_ready: AtomicBool,
    main_window_show_requested: AtomicBool,
    is_exiting: AtomicBool,
}

impl Default for ClientState {
    fn default() -> Self {
        Self {
            backend: BackendContext::new(),
            disk_catalog: Mutex::new(DiskCatalogState::default()),
            network_client: Mutex::new(NetworkClientState::default()),
            runtime_rescan_running: Mutex::new(false),
            main_window_ready: AtomicBool::new(false),
            main_window_show_requested: AtomicBool::new(true),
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
        self.main_window_show_requested.store(true, Ordering::SeqCst);
    }

    pub fn take_main_window_show_request(&self) -> bool {
        self.main_window_show_requested.swap(false, Ordering::SeqCst)
    }

    pub fn mark_exiting(&self) {
        self.is_exiting.store(true, Ordering::SeqCst);
    }

    pub fn is_exiting(&self) -> bool {
        self.is_exiting.load(Ordering::SeqCst)
    }
}
