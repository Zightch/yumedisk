//! Shared harness for the draft flow tests.

use super::SubmitNetworkDraftRequest;
use super::submit::submit_with;
use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::network_client::NetworkClientState;
use host_runtime::session::SessionSlot;
use network_core::SessionMetadata;
use std::env;
use std::ffi::OsString;
use std::fs;
use std::path::Path;
use std::path::PathBuf;
use std::sync::Mutex;
use std::sync::OnceLock;

static TEST_HOME_LOCK: OnceLock<Mutex<()>> = OnceLock::new();
pub(super) const TEST_CLAIM_CODE: &str =
    "A1b2C3d4E5f6G7h8abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ab";
pub(super) const TEST_DISK_ID: &str = "A1b2C3d4E5f6G7h8";

struct TestHomeGuard {
    previous_userprofile: Option<OsString>,
    previous_home: Option<OsString>,
    path: PathBuf,
}

fn submit_network_draft_for_test(
    backend: &SessionSlot,
    runtime_store: &mut DiskRuntimeStore,
    network_client_mutex: &Mutex<NetworkClientState>,
    request: SubmitNetworkDraftRequest,
) -> Result<(), crate::api_error::ApiError> {
    let errors = super::collect_network_draft_item_errors(
        runtime_store,
        network_client_mutex,
        &request.draft_id,
    )?;
    if let Some(item) = errors.into_iter().next() {
        return Err(crate::api_error::ApiError::new(
            item.error.code,
            item.error.message,
            item.error.detail,
        ));
    }
    let result = submit_with(network_client_mutex, request, |prepared| {
        prepared.commit(backend, runtime_store)
    });
    result.and_then(|result| {
        if result.committed {
            Ok(())
        } else if let Some(item) = result.item_errors.into_iter().next() {
            Err(crate::api_error::ApiError::new(
                item.error.code,
                item.error.message,
                item.error.detail,
            ))
        } else {
            Err(crate::api_error::ApiError::new(
                "network-session-unavailable",
                "网络连接或会话已经失效",
                None,
            ))
        }
    })
}

impl TestHomeGuard {
    fn new(path: PathBuf) -> Self {
        fs::create_dir_all(&path).expect("test home directory should be created");
        let previous_userprofile = env::var_os("USERPROFILE");
        let previous_home = env::var_os("HOME");
        unsafe {
            env::set_var("USERPROFILE", &path);
            env::set_var("HOME", &path);
        }
        Self {
            previous_userprofile,
            previous_home,
            path,
        }
    }
}

impl Drop for TestHomeGuard {
    fn drop(&mut self) {
        match &self.previous_userprofile {
            Some(value) => unsafe { env::set_var("USERPROFILE", value) },
            None => unsafe { env::remove_var("USERPROFILE") },
        }
        match &self.previous_home {
            Some(value) => unsafe { env::set_var("HOME", value) },
            None => unsafe { env::remove_var("HOME") },
        }
        let _ = fs::remove_dir_all(&self.path);
    }
}

fn with_test_home<T>(name: &str, run: impl FnOnce(&Path) -> T) -> T {
    let _guard = TEST_HOME_LOCK
        .get_or_init(|| Mutex::new(()))
        .lock()
        .expect("test home lock should not be poisoned");
    let path = env::temp_dir().join(format!(
        "tauri-client-network-draft-flow-{}-{}",
        std::process::id(),
        name
    ));
    let _ = fs::remove_dir_all(&path);
    let home_guard = TestHomeGuard::new(path);
    run(&home_guard.path)
}

fn sample_metadata() -> SessionMetadata {
    SessionMetadata {
        disk_size_bytes: 4096,
        read_only: false,
        backend_id: [0; 16],
    }
}

fn sample_metadata_with_backend(backend_id: [u8; 16]) -> SessionMetadata {
    SessionMetadata {
        backend_id,
        ..sample_metadata()
    }
}

mod item;
mod submission;
