//! Browser import preview tests.

use super::prepare::ensure_preview_network_disk_is_unique;
use super::prepare::resolve_entry_preview;
use crate::state::browser_import_preview::BrowserImportPreviewPreparedSelection;
use std::io::{Read, Write};
use std::net::TcpListener;
use std::thread;

use network_core::SessionLifecycleState;
use network_core::SessionMetadata;

use crate::network::test_support::claim_code_for_disk;
use crate::network::test_support::open_test_session;
use crate::network::test_support::start_gateway;
use crate::state::disk_runtime::DiskRuntime;
use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::network_client::NetworkClientState;
use crate::state::network_client::NetworkDiskKey;
use crate::state::network_client::OpenedNetworkDiskSession;

#[test]
fn prepared_selection_retains_terminal_session_and_metadata() {
    let disk_id = "A1b2C3d4E5f6G7h8";
    let gateway = start_gateway(
        disk_id,
        &claim_code_for_disk(disk_id),
        SessionMetadata {
            disk_size_bytes: 4096,
            read_only: false,
            backend_id: [0; 16],
        },
    );
    let mut network_client = NetworkClientState::default();
    let opened = open_test_session(&mut network_client, &gateway, false);
    opened.session.close().expect("session should close");
    let selection = BrowserImportPreviewPreparedSelection {
        display_name: "disk-a".to_string(),
        server_url: gateway.server_url().to_string(),
        claim_code: gateway.claim_code().to_string(),
        remote_disk_id: gateway.disk_id().to_string(),
        logical_session_id: opened.logical_session_id,
        session: opened.session,
        metadata: opened.metadata,
        compact: opened.compact,
    };

    assert_eq!(
        selection.session.status().lifecycle,
        SessionLifecycleState::Closed
    );
    assert_eq!(selection.metadata.disk_size_bytes, 4096);
}

#[test]
fn preview_uniqueness_rejects_an_existing_network_disk_key() {
    let server_url = "zydn://127.0.0.1:9741";
    let remote_disk_id = "A1b2C3d4E5f6G7h8";
    let key = NetworkDiskKey::new(server_url, remote_disk_id);
    let mut runtime_store = DiskRuntimeStore::default();
    runtime_store.insert_runtime(DiskRuntime::new_network(
        "disk-1".to_string(),
        "existing-disk".to_string(),
        false,
        server_url.to_string(),
        remote_disk_id.to_string(),
        "claim".to_string(),
        4096,
        false,
        false,
        false,
        false,
    ));

    let error = ensure_preview_network_disk_is_unique(
        &runtime_store,
        &NetworkClientState::default(),
        &key,
        &SessionMetadata {
            disk_size_bytes: 4096,
            read_only: false,
            backend_id: [1; 16],
        },
    )
    .expect_err("an existing network disk key should be rejected");

    assert_eq!(error.code, "network-disk-duplicate");
}

#[test]
fn preview_uniqueness_rejects_an_existing_backend() {
    let disk_id = "A1b2C3d4E5f6G7h8";
    let gateway = start_gateway(
        disk_id,
        &claim_code_for_disk(disk_id),
        SessionMetadata {
            disk_size_bytes: 4096,
            read_only: false,
            backend_id: [2; 16],
        },
    );
    let server_url = gateway.server_url().to_string();
    let mut network_client = NetworkClientState::default();
    let opened = open_test_session(&mut network_client, &gateway, false);
    network_client.insert_opened_session(OpenedNetworkDiskSession {
        logical_session_id: opened.logical_session_id,
        key: NetworkDiskKey::new(server_url.as_str(), gateway.disk_id()),
        session: opened.session,
        metadata: opened.metadata,
        compact: opened.compact,
    });

    let error = ensure_preview_network_disk_is_unique(
        &DiskRuntimeStore::default(),
        &network_client,
        &NetworkDiskKey::new(server_url.as_str(), "new-disk"),
        &SessionMetadata {
            disk_size_bytes: 4096,
            read_only: true,
            backend_id: [2; 16],
        },
    )
    .expect_err("an existing backend should be rejected");

    assert_eq!(error.code, "network-backend-conflict");
}

#[test]
fn preview_uniqueness_accepts_a_new_key_and_backend() {
    let error = ensure_preview_network_disk_is_unique(
        &DiskRuntimeStore::default(),
        &NetworkClientState::default(),
        &NetworkDiskKey::new("zydn://127.0.0.1:9743", "new-disk"),
        &SessionMetadata {
            disk_size_bytes: 4096,
            read_only: false,
            backend_id: [3; 16],
        },
    );

    assert!(error.is_ok());
}

#[test]
fn resolves_entry_preview_from_http_endpoint() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
    let address = listener.local_addr().expect("address should exist");
    thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        let mut request = [0_u8; 2048];
        let _ = stream.read(&mut request);
        let body = r#"{"display_name":"disk-a","server_url":"zydn://127.0.0.1:9736","claim_code":"claim-1"}"#;
        let response = format!(
            "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
            body.len(),
            body
        );
        stream
            .write_all(response.as_bytes())
            .expect("response should write");
    });
    let entry_url = format!("http://{}/api/browser-import/entry?token=abc", address);

    let preview = resolve_entry_preview(&entry_url).expect("preview should resolve");
    assert_eq!(preview.display_name, "disk-a");
    assert_eq!(preview.server_url, "zydn://127.0.0.1:9736");
    assert_eq!(preview.claim_code, "claim-1");
    assert!(preview.received_at_ms > 0);
}

#[test]
fn rejects_entry_preview_with_invalid_server_url() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
    let address = listener.local_addr().expect("address should exist");
    thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        let mut request = [0_u8; 2048];
        let _ = stream.read(&mut request);
        let body =
            r#"{"display_name":"disk-b","server_url":"127.0.0.1:9737","claim_code":"claim-2"}"#;
        let response = format!(
            "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
            body.len(),
            body
        );
        stream
            .write_all(response.as_bytes())
            .expect("response should write");
    });
    let entry_url = format!("http://{}/api/browser-import/entry?token=def", address);

    let error = resolve_entry_preview(&entry_url).expect_err("server URL should fail");
    assert_eq!(error.reason(), "entry_server_url_invalid");
}
