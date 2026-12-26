use crate::api_error::ApiError;
use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::network_client::NetworkClientState;
use crate::state::network_client::NetworkDiskKey;

/// 提交或确认网络盘前的唯一性检查入口：远端盘键与 backend 键都必须未被占用。
pub fn ensure_unique_network_disk(
    runtime_store: &DiskRuntimeStore,
    network_client: &NetworkClientState,
    key: &NetworkDiskKey,
    backend_id: &[u8; 16],
    excluded_draft_id: Option<&str>,
) -> Result<(), ApiError> {
    ensure_unique_network_key(runtime_store, network_client, key, excluded_draft_id)?;
    ensure_unique_network_backend(
        network_client,
        &key.server_url,
        backend_id,
        excluded_draft_id,
    )
}

pub fn ensure_unique_network_key(
    runtime_store: &DiskRuntimeStore,
    network_client: &NetworkClientState,
    key: &NetworkDiskKey,
    excluded_draft_id: Option<&str>,
) -> Result<(), ApiError> {
    if runtime_store.reserved_disks().any(|runtime| {
        runtime.server_url() == Some(key.server_url.as_str())
            && runtime.remote_disk_id() == Some(key.remote_disk_id.as_str())
    }) {
        return Err(ApiError::new(
            "network-disk-duplicate",
            "网络盘已存在",
            Some(format!("{} | {}", key.server_url, key.remote_disk_id)),
        ));
    }

    for draft_id in network_client.draft_ids_for_server(&key.server_url) {
        if excluded_draft_id.is_some_and(|excluded| excluded == draft_id) {
            continue;
        }

        let is_duplicate = network_client
            .draft(&draft_id)
            .map(|draft| draft.items.contains_key(&key.remote_disk_id))
            .unwrap_or(false);
        if is_duplicate {
            return Err(ApiError::new(
                "network-disk-duplicate",
                "网络盘已存在",
                Some(format!("{} | {}", key.server_url, key.remote_disk_id)),
            ));
        }
    }

    Ok(())
}

pub fn ensure_unique_network_backend(
    network_client: &NetworkClientState,
    server_url: &str,
    backend_id: &[u8; 16],
    excluded_draft_id: Option<&str>,
) -> Result<(), ApiError> {
    for draft_id in network_client.draft_ids_for_server(server_url) {
        if excluded_draft_id.is_some_and(|excluded| excluded == draft_id) {
            continue;
        }

        let is_conflict = network_client
            .draft(&draft_id)
            .map(|draft| {
                draft
                    .items
                    .values()
                    .any(|item| item.metadata.backend_id == *backend_id)
            })
            .unwrap_or(false);
        if is_conflict {
            return Err(network_backend_conflict_error(server_url, backend_id));
        }
    }

    for key in network_client.opened_session_keys_for_server(server_url) {
        let is_conflict = network_client
            .opened_session(&key)
            .map(|session| session.metadata.backend_id == *backend_id)
            .unwrap_or(false);
        if is_conflict {
            return Err(network_backend_conflict_error(server_url, backend_id));
        }
    }

    Ok(())
}

fn network_backend_conflict_error(server_url: &str, backend_id: &[u8; 16]) -> ApiError {
    ApiError::new(
        "network-backend-conflict",
        "网络盘后端冲突",
        Some(format!(
            "{} | {}",
            server_url,
            format_backend_id_hex(backend_id)
        )),
    )
}

fn format_backend_id_hex(backend_id: &[u8; 16]) -> String {
    let mut text = String::with_capacity(backend_id.len() * 2);
    for byte in backend_id {
        use std::fmt::Write as _;

        let _ = write!(&mut text, "{:02x}", byte);
    }
    text
}

#[cfg(test)]
mod tests {
    use crate::network::test_support::claim_code_for_disk;
    use crate::network::test_support::open_test_session;
    use crate::network::test_support::start_gateway;
    use network_core::SessionMetadata;

    use super::ensure_unique_network_backend;
    use super::ensure_unique_network_key;
    use crate::state::disk_runtime::DiskRuntime;
    use crate::state::disk_runtime::DiskRuntimeStore;
    use crate::state::network_client::NetworkClientState;
    use crate::state::network_client::NetworkCreateDraft;
    use crate::state::network_client::NetworkDiskKey;
    use crate::state::network_client::NetworkDraftItem;
    use crate::state::network_client::OpenedNetworkDiskSession;

    fn metadata_with_backend(backend_id: [u8; 16]) -> SessionMetadata {
        SessionMetadata {
            disk_size_bytes: 4096,
            read_only: false,
            backend_id,
        }
    }

    #[test]
    fn duplicate_network_key_is_rejected_when_runtime_exists() {
        let mut runtime_store = DiskRuntimeStore::default();
        runtime_store.insert_runtime(DiskRuntime::new_network(
            "disk-1".to_string(),
            "runtime-disk".to_string(),
            false,
            "127.0.0.1:9000".to_string(),
            "A1b2C3d4E5f6G7h8".to_string(),
            "claim-1".to_string(),
            4096,
            false,
            false,
            false,
            false,
        ));

        let network_client = NetworkClientState::default();
        let error = ensure_unique_network_key(
            &runtime_store,
            &network_client,
            &NetworkDiskKey::new("127.0.0.1:9000", "A1b2C3d4E5f6G7h8"),
            None,
        )
        .expect_err("duplicate runtime key should fail");

        assert_eq!(error.code, "network-disk-duplicate");
    }

    #[test]
    fn duplicate_network_key_is_rejected_when_other_draft_exists() {
        let runtime_store = DiskRuntimeStore::default();
        let disk_id = "Z9y8X7w6V5u4T3s2";
        let gateway = start_gateway(
            disk_id,
            &claim_code_for_disk(disk_id),
            metadata_with_backend([0; 16]),
        );
        let server_url = gateway.server_url().to_string();
        let mut network_client = NetworkClientState::default();
        let opened = open_test_session(&mut network_client, &gateway, false);

        let mut draft = NetworkCreateDraft::new("draft-1".to_string(), server_url.clone());
        draft.insert_item(NetworkDraftItem {
            logical_session_id: opened.logical_session_id,
            key: NetworkDiskKey::new(server_url.as_str(), disk_id),
            disk_name: "draft-disk".to_string(),
            auth_material: gateway.claim_code().to_string(),
            session: opened.session,
            metadata: opened.metadata,
            compact: opened.compact,
        });
        network_client.insert_draft(draft);

        let error = ensure_unique_network_key(
            &runtime_store,
            &network_client,
            &NetworkDiskKey::new(server_url.as_str(), disk_id),
            Some("draft-2"),
        )
        .expect_err("duplicate draft key should fail");

        assert_eq!(error.code, "network-disk-duplicate");
    }

    #[test]
    fn duplicate_network_backend_is_rejected_when_other_draft_exists() {
        let disk_id = "A1b2C3d4E5f6G7h8";
        let gateway = start_gateway(
            disk_id,
            &claim_code_for_disk(disk_id),
            metadata_with_backend([7; 16]),
        );
        let server_url = gateway.server_url().to_string();
        let mut network_client = NetworkClientState::default();
        let opened = open_test_session(&mut network_client, &gateway, false);

        let mut draft = NetworkCreateDraft::new("draft-1".to_string(), server_url.clone());
        draft.insert_item(NetworkDraftItem {
            logical_session_id: opened.logical_session_id,
            key: NetworkDiskKey::new(server_url.as_str(), disk_id),
            disk_name: "draft-disk".to_string(),
            auth_material: gateway.claim_code().to_string(),
            session: opened.session,
            metadata: opened.metadata,
            compact: opened.compact,
        });
        network_client.insert_draft(draft);

        let error = ensure_unique_network_backend(
            &network_client,
            server_url.as_str(),
            &[7; 16],
            Some("draft-2"),
        )
        .expect_err("duplicate draft backend should fail");

        assert_eq!(error.code, "network-backend-conflict");
    }

    #[test]
    fn duplicate_network_backend_is_rejected_when_opened_session_exists() {
        let disk_id = "Q1w2E3r4T5y6U7i8";
        let gateway = start_gateway(
            disk_id,
            &claim_code_for_disk(disk_id),
            metadata_with_backend([9; 16]),
        );
        let server_url = gateway.server_url().to_string();
        let mut network_client = NetworkClientState::default();
        let opened = open_test_session(&mut network_client, &gateway, false);
        network_client.insert_opened_session(OpenedNetworkDiskSession {
            logical_session_id: opened.logical_session_id,
            key: NetworkDiskKey::new(server_url.as_str(), disk_id),
            session: opened.session,
            metadata: opened.metadata,
            compact: opened.compact,
        });

        let error =
            ensure_unique_network_backend(&network_client, server_url.as_str(), &[9; 16], None)
                .expect_err("duplicate opened session backend should fail");

        assert_eq!(error.code, "network-backend-conflict");
    }

    #[test]
    fn duplicate_network_backend_ignores_excluded_draft() {
        let disk_id = "A1b2C3d4E5f6G7h8";
        let gateway = start_gateway(
            disk_id,
            &claim_code_for_disk(disk_id),
            metadata_with_backend([3; 16]),
        );
        let server_url = gateway.server_url().to_string();
        let mut network_client = NetworkClientState::default();
        let opened = open_test_session(&mut network_client, &gateway, false);

        let mut draft = NetworkCreateDraft::new("draft-1".to_string(), server_url.clone());
        draft.insert_item(NetworkDraftItem {
            logical_session_id: opened.logical_session_id,
            key: NetworkDiskKey::new(server_url.as_str(), disk_id),
            disk_name: "draft-disk".to_string(),
            auth_material: gateway.claim_code().to_string(),
            session: opened.session,
            metadata: opened.metadata,
            compact: opened.compact,
        });
        network_client.insert_draft(draft);

        ensure_unique_network_backend(
            &network_client,
            server_url.as_str(),
            &[3; 16],
            Some("draft-1"),
        )
        .expect("excluded draft should not conflict with itself");
    }
}
