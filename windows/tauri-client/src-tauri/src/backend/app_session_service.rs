use std::collections::BTreeMap;

use crate::api_error::ApiError;
use crate::backend::persistence_service;
use crate::state::client_state::ClientState;
use crate::state::disk_runtime::NetworkServerTlsPolicyStatus;

#[derive(Debug, Clone)]
pub struct AppSessionSnapshot {
    pub ready: bool,
    pub state_text: String,
}

#[derive(Debug, Clone)]
pub struct RestoreClientStateSnapshot {
    pub undecided_network_server_addrs: Vec<String>,
}

pub fn restore_client_state(state: &ClientState) -> Result<RestoreClientStateSnapshot, ApiError> {
    state.backend.close();

    let restored_state = persistence_service::load_client_state()?;

    state
        .backend
        .set_session_config(restored_state.session_config)
        .map_err(|error| {
            ApiError::new(
                "invalid-session-config",
                "Session 配置无效",
                Some(error.as_code().to_string()),
            )
        })?;

    {
        let mut disk_catalog = state
            .disk_catalog
            .lock()
            .expect("disk catalog mutex should not be poisoned");
        disk_catalog.replace_runtime_store(restored_state.disk_runtime_store);
    }

    Ok(RestoreClientStateSnapshot {
        undecided_network_server_addrs: restored_state.undecided_network_server_addrs,
    })
}

pub fn open_app_session(state: &ClientState) -> Result<AppSessionSnapshot, ApiError> {
    if !state.backend.open() {
        return Err(ApiError::new(
            "backend-session-open-failed",
            "打开 BackendRust session 失败",
            Some(state.backend.query_session_state_text()),
        ));
    }

    Ok(AppSessionSnapshot {
        ready: true,
        state_text: state.backend.query_session_state_text(),
    })
}

pub fn persist_network_server_tls_decisions(
    state: &ClientState,
    decisions: BTreeMap<String, bool>,
) -> Result<(), ApiError> {
    let normalized_decisions = normalize_network_server_tls_decisions(decisions)?;
    if normalized_decisions.is_empty() {
        return Ok(());
    }

    let mut disk_catalog = state
        .disk_catalog
        .lock()
        .expect("disk catalog mutex should not be poisoned");
    let runtime_store = disk_catalog.runtime_store_mut();

    for (server_addr, requested_require_tls) in &normalized_decisions {
        match runtime_store.network_server_tls_policy_status(server_addr) {
            NetworkServerTlsPolicyStatus::Undecided => {}
            NetworkServerTlsPolicyStatus::Decided { require_tls }
                if require_tls == *requested_require_tls => {}
            NetworkServerTlsPolicyStatus::Decided { .. } => {
                return Err(ApiError::new(
                    "network-server-tls-policy-conflict",
                    "网络服务器 TLS 策略冲突",
                    Some(server_addr.clone()),
                ));
            }
            NetworkServerTlsPolicyStatus::Absent => {
                return Err(ApiError::new(
                    "network-server-tls-policy-not-found",
                    "网络服务器 TLS 策略不存在",
                    Some(server_addr.clone()),
                ));
            }
        }
    }

    for (server_addr, require_tls) in normalized_decisions {
        runtime_store.set_network_server_require_tls(server_addr, require_tls);
    }

    persistence_service::save_client_state(&state.backend, runtime_store)
}

fn normalize_network_server_tls_decisions(
    decisions: BTreeMap<String, bool>,
) -> Result<BTreeMap<String, bool>, ApiError> {
    let mut normalized = BTreeMap::new();

    for (server_addr, require_tls) in decisions {
        let trimmed_server_addr = server_addr.trim();
        if trimmed_server_addr.is_empty() {
            return Err(ApiError::new(
                "invalid-network-server-addr",
                "服务器地址不能为空",
                None,
            ));
        }

        normalized.insert(trimmed_server_addr.to_string(), require_tls);
    }

    Ok(normalized)
}

#[cfg(test)]
mod tests {
    use std::collections::BTreeMap;
    use std::env;
    use std::path::PathBuf;
    use std::time::SystemTime;
    use std::time::UNIX_EPOCH;

    use crate::state::client_config;
    use crate::state::client_config::PersistedAppSessionConfig;
    use crate::state::client_config::PersistedClientConfig;
    use crate::state::client_config::PersistedDiskMediaConfig;
    use crate::state::client_config::PersistedDiskRecord;
    use crate::state::disk_runtime::NetworkServerTlsPolicyStatus;

    use super::persist_network_server_tls_decisions;
    use super::restore_client_state;
    use crate::state::client_state::ClientState;

    #[test]
    fn persist_network_server_tls_decisions_saves_undecided_server_policy() {
        let temp_home = unique_test_home_dir("persist_network_server_tls_decisions");
        let env_guard = TestHomeGuard::new(&temp_home);
        let config = PersistedClientConfig {
            version: client_config::CONFIG_VERSION,
            session_config: PersistedAppSessionConfig {
                heartbeat_interval_ms: 1000,
                initial_response_queue_capacity: 16,
                initial_session_notice_queue_capacity: 8,
            },
            network_server_require_tls: BTreeMap::new(),
            disks: vec![PersistedDiskRecord {
                local_disk_id: "disk-1".to_string(),
                disk_name: "network-disk".to_string(),
                auto_mount: false,
                configured_read_only: false,
                read_split_bytes: 0,
                media: PersistedDiskMediaConfig::Network {
                    server_addr: "127.0.0.1:9001".to_string(),
                    remote_disk_id: "remote-a".to_string(),
                    auth_material: "claim-a".to_string(),
                    capacity_bytes: 4096,
                    source_read_only: false,
                    cache_enabled: false,
                    compression_enabled: false,
                },
            }],
        };
        client_config::save_client_config(&config).expect("config should be saved");

        let state = ClientState::default();
        let restore_snapshot = restore_client_state(&state).expect("restore should succeed");
        assert_eq!(
            restore_snapshot.undecided_network_server_addrs,
            vec!["127.0.0.1:9001".to_string()]
        );

        persist_network_server_tls_decisions(
            &state,
            BTreeMap::from([("127.0.0.1:9001".to_string(), false)]),
        )
        .expect("persist should succeed");

        let persisted = client_config::load_client_config().expect("config should load");
        assert_eq!(
            persisted.network_server_require_tls.get("127.0.0.1:9001"),
            Some(&false),
        );

        let disk_catalog = state
            .disk_catalog
            .lock()
            .expect("disk catalog mutex should not be poisoned");
        assert_eq!(
            disk_catalog
                .runtime_store()
                .network_server_tls_policy_status("127.0.0.1:9001"),
            NetworkServerTlsPolicyStatus::Decided { require_tls: false }
        );

        drop(env_guard);
        let _ = std::fs::remove_dir_all(temp_home);
    }

    fn unique_test_home_dir(test_name: &str) -> PathBuf {
        let unique = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .expect("system time should be valid")
            .as_nanos();
        std::env::temp_dir().join(format!("{}_{}", unique, test_name))
    }

    struct TestHomeGuard {
        previous_userprofile: Option<std::ffi::OsString>,
        previous_home: Option<std::ffi::OsString>,
    }

    impl TestHomeGuard {
        fn new(path: &PathBuf) -> Self {
            let previous_userprofile = env::var_os("USERPROFILE");
            let previous_home = env::var_os("HOME");
            unsafe {
                env::set_var("USERPROFILE", path);
                env::set_var("HOME", path);
            }
            Self {
                previous_userprofile,
                previous_home,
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
        }
    }
}
