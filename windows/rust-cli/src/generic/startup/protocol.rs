use host_runtime::protocol::{
    ProtocolAction, ProtocolError, fetch_entry_preview, parse_protocol_action,
};

type EntryPreview = host_runtime::protocol::EntryPreview<String>;

pub fn resolve_entry_preview(uri: &str) -> Result<EntryPreview, ProtocolError> {
    let ProtocolAction::ImportNetworkDisk { entry_url } = parse_protocol_action(uri)? else {
        return Err(ProtocolError::new(
            "unsupported_protocol_action",
            None,
            None,
        ));
    };
    fetch_entry_preview(&entry_url)
}

#[cfg(test)]
mod tests {
    use super::EntryPreview;
    use super::resolve_entry_preview;
    use std::io::{Read, Write};
    use std::net::TcpListener;
    use std::thread;

    #[test]
    fn resolves_entry_preview_from_http_endpoint() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("listener should bind");
        let address = listener.local_addr().expect("address should exist");
        thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("accept should succeed");
            let mut request = [0_u8; 2048];
            let _ = stream.read(&mut request);
            let body = r#"{"display_name":"disk-a","server_url":"zydn://127.0.0.1:9736","claim_code":"claim-1","consume_url":"http://127.0.0.1:39081/api/browser-import/consume?token=abc"}"#;
            let response = format!(
                "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                body.len(),
                body
            );
            stream
                .write_all(response.as_bytes())
                .expect("response should write");
        });
        let protocol_uri = format!(
            "yumedisk://import-network-disk?entry={}",
            url::form_urlencoded::byte_serialize(
                format!("http://{}/api/browser-import/entry?token=abc", address).as_bytes()
            )
            .collect::<String>()
        );

        let preview = resolve_entry_preview(&protocol_uri).expect("preview should resolve");
        assert_eq!(
            preview,
            EntryPreview {
                display_name: "disk-a".to_string(),
                server_url: "zydn://127.0.0.1:9736".to_string(),
                claim_code: "claim-1".to_string(),
                consume_url: "http://127.0.0.1:39081/api/browser-import/consume?token=abc"
                    .to_string(),
            }
        );
    }
}
