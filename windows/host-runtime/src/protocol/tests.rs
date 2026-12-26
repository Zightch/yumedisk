//! URI parsing tests.

use super::parse_protocol_action;

use super::ProtocolAction;

#[test]
fn parses_diagnostics_protocol_actions() {
    assert_eq!(
        parse_protocol_action("yumedisk://diagnostics?action=start").expect("start"),
        ProtocolAction::StartDiagnostics
    );
    assert_eq!(
        parse_protocol_action("yumedisk://diagnostics?action=stop").expect("stop"),
        ProtocolAction::StopDiagnostics
    );
}

#[test]
fn rejects_unknown_diagnostics_action() {
    let error = parse_protocol_action("yumedisk://diagnostics?action=restart")
        .expect_err("unknown action should fail");
    assert_eq!(error.reason(), "invalid_diagnostics_action");
}

#[test]
fn parses_retry_invalid_network_disks_protocol_action() {
    assert_eq!(
        parse_protocol_action("yumedisk://network?action=retry-invalid-network-disks")
            .expect("retry action should parse"),
        ProtocolAction::RetryInvalidNetworkDisks
    );
}

#[test]
fn rejects_invalid_network_protocol_action_shapes() {
    for uri in [
        "yumedisk://network",
        "yumedisk://network?action=retry-invalid-network-disks&extra=1",
        "yumedisk://network?action=retry-other",
        "yumedisk://network/extra?action=retry-invalid-network-disks",
        "yumedisk:///network?action=retry-invalid-network-disks",
    ] {
        let error = parse_protocol_action(uri).expect_err("invalid action should reject");
        assert_eq!(error.reason(), "invalid_network_action", "uri={uri}");
    }
    assert_eq!(
        parse_protocol_action("yumedisk://other?action=retry-invalid-network-disks")
            .expect_err("wrong host should reject")
            .reason(),
        "unsupported_protocol_action"
    );
}

#[test]
fn parses_import_network_disk_protocol_uri() {
    let route = parse_protocol_action(
        "yumedisk://import-network-disk?entry=http%3A%2F%2F127.0.0.1%3A39081%2Fapi%2Fbrowser-import%2Fentry%3Ftoken%3Dabc",
    )
    .expect("route should parse");
    assert_eq!(
        route,
        ProtocolAction::ImportNetworkDisk {
            entry_url: "http://127.0.0.1:39081/api/browser-import/entry?token=abc".to_string()
        }
    );
}

#[test]
fn rejects_protocol_uri_without_entry() {
    let error = parse_protocol_action("yumedisk://import-network-disk")
        .expect_err("route should reject missing entry");
    assert_eq!(error.reason(), "missing_entry");
}

#[test]
fn consumer_requirement_does_not_change_the_http_status() {
    use std::io::{Read, Write};
    use std::net::TcpListener;
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let url = format!("http://{}/entry", listener.local_addr().unwrap());
    let server = std::thread::spawn(move || {
        for _ in 0..2 {
            let (mut stream, _) = listener.accept().unwrap();
            let mut buf = [0; 2048];
            let _ = stream.read(&mut buf).unwrap();
            let body = r#"{"display_name":"disk","server_url":"zydn://127.0.0.1:9736","claim_code":"claim"}"#;
            write!(
                stream,
                "HTTP/1.1 201 Created\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{body}",
                body.len()
            )
            .unwrap();
        }
    });
    let err = super::fetch_entry_preview::<String>(&url).unwrap_err();
    assert_eq!(err.reason(), "entry_json_invalid");
    assert_eq!(err.status_code(), Some(201));
    assert!(
        super::fetch_entry_preview::<Option<String>>(&url)
            .unwrap()
            .consume_url
            .is_none()
    );
    server.join().unwrap();
}
