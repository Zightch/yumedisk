use super::*;
use std::io::Read;
use std::io::Write;
use std::net::TcpListener;
use std::thread;

fn frame_bytes(payload: &[u8]) -> Vec<u8> {
    let mut frame = Vec::with_capacity(4 + payload.len());
    frame.extend_from_slice(&((payload.len() - 1) as u32).to_be_bytes());
    frame.extend_from_slice(payload);
    frame
}

fn expect_bootstrap_err(
    result: Result<BootstrappedTransport, NetworkClientError>,
) -> NetworkClientError {
    match result {
        Ok(_) => panic!("expected bootstrap failure"),
        Err(error) => error,
    }
}

#[test]
fn frame_decoder_handles_half_sticky_and_cross_frame_input() {
    let mut decoder = FrameDecoder::new();
    let first = frame_bytes(b"abc");
    let second = frame_bytes(b"defgh");
    assert!(decoder.push(&first[..2]).unwrap().is_empty());
    assert_eq!(decoder.buffered_bytes(), 2);
    assert!(decoder.push(&first[2..4]).unwrap().is_empty());
    assert_eq!(decoder.buffered_bytes(), 4);
    assert_eq!(decoder.push(&first[4..]).unwrap(), vec![b"abc".to_vec()]);
    assert_eq!(decoder.buffered_bytes(), 0);
    let mut combined = first.clone();
    combined.extend_from_slice(&second);
    combined.extend_from_slice(&frame_bytes(b"ij"));
    let frames = decoder.push(&combined).unwrap();
    assert_eq!(
        frames,
        vec![b"abc".to_vec(), b"defgh".to_vec(), b"ij".to_vec()]
    );
    assert_eq!(decoder.buffered_bytes(), 0);
    assert!(decoder.push(&second[..3]).unwrap().is_empty());
    assert_eq!(decoder.buffered_bytes(), 3);
    let mut fresh = FrameDecoder::new();
    assert!(fresh.push(&[0, 0]).unwrap().is_empty());
    assert_eq!(fresh.buffered_bytes(), 2);
}

#[test]
fn frame_decoder_rejects_out_of_range_lengths() {
    let mut decoder = FrameDecoder::new();
    let mut too_large = (MAX_FRAME_PAYLOAD_BYTES as u32).to_be_bytes().to_vec();
    too_large.extend_from_slice(&[0u8; 8]);
    assert!(matches!(
        decoder.push(&too_large),
        Err(NetworkClientError::Protocol(_))
    ));
    let mut max_uint = u32::MAX.to_be_bytes().to_vec();
    max_uint.extend_from_slice(&[0u8; 8]);
    let mut decoder = FrameDecoder::new();
    assert!(decoder.push(&max_uint).is_err());
    let mut one_byte = FrameDecoder::new();
    let frames = one_byte.push(&[0, 0, 0, 0, 0x7A]).unwrap();
    assert_eq!(frames, vec![vec![0x7A]]);
}

#[test]
fn encode_frame_rejects_empty_and_oversized_payloads() {
    assert!(encode_frame(&[]).is_err());
    assert!(encode_frame(&vec![0u8; MAX_FRAME_PAYLOAD_BYTES + 1]).is_err());
    let encoded = encode_frame(&[1, 2, 3]).unwrap();
    assert_eq!(encoded, vec![0, 0, 0, 2, 1, 2, 3]);
}

#[test]
fn plain_bootstrap_exchanges_hello_and_keeps_tls_absent() {
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let port = listener.local_addr().unwrap().port();
    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().unwrap();
        let mut hello = [0u8; 12];
        stream.read_exact(&mut hello).unwrap();
        assert_eq!(hello[0..4], *b"YDHL");
        assert_eq!(hello[4], 2);
        assert_eq!(hello[5], 1);
        assert_eq!(hello[6..12], [0u8; 6]);
        let mut response = [0u8; 12];
        response[0..4].copy_from_slice(b"YDHL");
        response[4] = 2;
        response[5] = 2;
        stream.write_all(&response).unwrap();
    });
    let url = ServerUrl::parse(&format!("zydn://127.0.0.1:{port}")).unwrap();
    let transport =
        bootstrap_with_budget_cancelled(&url, Duration::from_millis(500), None).unwrap();
    assert!(transport.tls.is_none());
    drop(transport);
    server.join().unwrap();
}

#[test]
fn plain_bootstrap_uses_the_shared_remaining_hello_budget() {
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let port = listener.local_addr().unwrap().port();
    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().unwrap();
        let mut hello = [0u8; 12];
        let _ = stream.read_exact(&mut hello);
        thread::sleep(Duration::from_millis(220));
        let mut response = [0u8; 12];
        response[0..4].copy_from_slice(b"YDHL");
        response[4] = 2;
        response[5] = 2;
        let _ = stream.write_all(&response);
    });
    let url = ServerUrl::parse(&format!("zydn://127.0.0.1:{port}")).unwrap();
    let started = Instant::now();
    let error = match bootstrap_with_budget_cancelled(&url, Duration::from_millis(120), None) {
        Ok(_) => panic!("stalled hello must fail"),
        Err(error) => error,
    };
    let elapsed = started.elapsed();
    assert!(matches!(error, NetworkClientError::Transport(_)));
    assert!(elapsed >= Duration::from_millis(100));
    assert!(elapsed < Duration::from_millis(210));
    server.join().unwrap();
}

#[test]
fn tls_scheme_starts_tls_before_sending_hello() {
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let port = listener.local_addr().unwrap().port();
    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().unwrap();
        let mut first = [0u8; 1];
        stream.read_exact(&mut first).unwrap();
        first[0]
    });
    let url = ServerUrl::parse(&format!("zydns://127.0.0.1:{port}")).unwrap();
    let error = match bootstrap_with_budget_cancelled(&url, Duration::from_millis(500), None) {
        Ok(_) => panic!("plaintext peer must not complete TLS bootstrap"),
        Err(error) => error,
    };
    assert!(matches!(
        error,
        NetworkClientError::Crypto(_) | NetworkClientError::Transport(_)
    ));
    let first = server.join().unwrap();
    assert_eq!(first, 0x16, "first byte must be a TLS handshake record");
}

#[test]
fn bootstrap_classifies_dns_and_connect_failures_as_retryable_transport() {
    let invalid = ServerUrl::parse("zydn://does-not-exist.invalid:7000").unwrap();
    let error = expect_bootstrap_err(bootstrap_with_budget_cancelled(
        &invalid,
        Duration::from_millis(300),
        None,
    ));
    assert!(matches!(error, NetworkClientError::Transport(_)));
    // A budget that is already exhausted must fail as a retryable timeout.
    let local = ServerUrl::parse("zydn://127.0.0.1:7000").unwrap();
    let error = expect_bootstrap_err(bootstrap_with_budget_cancelled(
        &local,
        Duration::ZERO,
        None,
    ));
    assert!(matches!(error, NetworkClientError::Transport(_)));
}

#[test]
fn bootstrap_dns_and_connect_deadline_timeouts_are_retryable_transport() {
    let runtime = tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
        .unwrap();
    let url = ServerUrl::parse("zydn://slow.invalid:7000").unwrap();
    let past = tokio::time::Instant::now() - Duration::from_millis(1);
    let error = match runtime.block_on(resolve_host(&url, past)) {
        Ok(_) => panic!("expired DNS deadline must fail"),
        Err(error) => error,
    };
    assert!(matches!(error, NetworkClientError::Transport(_)));
    let address: std::net::SocketAddr = "127.0.0.1:7000".parse().unwrap();
    let error = match runtime.block_on(connect_tcp(vec![address], past)) {
        Ok(_) => panic!("expired connect deadline must fail"),
        Err(error) => error,
    };
    assert!(matches!(error, NetworkClientError::Transport(_)));
    runtime.shutdown_background();
}

#[test]
fn bootstrap_classifies_tls_handshake_timeout_as_retryable_transport() {
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let port = listener.local_addr().unwrap().port();
    let server = thread::spawn(move || {
        let (stream, _) = listener.accept().unwrap();
        thread::sleep(Duration::from_millis(250));
        drop(stream);
    });
    let url = ServerUrl::parse(&format!("zydns://127.0.0.1:{port}")).unwrap();
    let started = Instant::now();
    let error = expect_bootstrap_err(bootstrap_with_budget_cancelled(
        &url,
        Duration::from_millis(120),
        None,
    ));
    assert!(matches!(error, NetworkClientError::Transport(_)));
    assert!(started.elapsed() >= Duration::from_millis(100));
    let _ = server.join();
}

#[test]
fn bootstrap_classifies_tls_handshake_failure_as_fatal_crypto() {
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let port = listener.local_addr().unwrap().port();
    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().unwrap();
        let mut first = [0u8; 1];
        let _ = stream.read_exact(&mut first);
        let _ = stream.write_all(b"HTTP/1.1 400 Bad Request\r\n\r\n");
        thread::sleep(Duration::from_millis(150));
    });
    let url = ServerUrl::parse(&format!("zydns://127.0.0.1:{port}")).unwrap();
    let error = expect_bootstrap_err(bootstrap_with_budget_cancelled(
        &url,
        Duration::from_millis(500),
        None,
    ));
    assert!(matches!(error, NetworkClientError::Crypto(_)), "{error:?}");
    server.join().unwrap();
}

#[test]
fn bootstrap_classifies_connect_failure_as_retryable_transport() {
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let port = listener.local_addr().unwrap().port();
    drop(listener);
    let url = ServerUrl::parse(&format!("zydn://127.0.0.1:{port}")).unwrap();
    let error = expect_bootstrap_err(bootstrap_with_budget_cancelled(
        &url,
        Duration::from_millis(500),
        None,
    ));
    assert!(matches!(error, NetworkClientError::Transport(_)));
}

#[test]
fn bootstrap_classifies_hello_protocol_failure_as_fatal_protocol() {
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let port = listener.local_addr().unwrap().port();
    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().unwrap();
        let mut hello = [0u8; 12];
        let _ = stream.read_exact(&mut hello);
        let mut response = [0u8; 12];
        response[0..4].copy_from_slice(b"BAD!");
        stream.write_all(&response).unwrap();
    });
    let url = ServerUrl::parse(&format!("zydn://127.0.0.1:{port}")).unwrap();
    let error = expect_bootstrap_err(bootstrap_with_budget_cancelled(
        &url,
        Duration::from_millis(500),
        None,
    ));
    assert!(matches!(error, NetworkClientError::Protocol(_)));
    server.join().unwrap();
}

#[test]
fn bootstrap_classifies_hello_eof_and_timeout_as_retryable_transport() {
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let port = listener.local_addr().unwrap().port();
    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().unwrap();
        let mut hello = [0u8; 12];
        let _ = stream.read_exact(&mut hello);
    });
    let url = ServerUrl::parse(&format!("zydn://127.0.0.1:{port}")).unwrap();
    let error = expect_bootstrap_err(bootstrap_with_budget_cancelled(
        &url,
        Duration::from_millis(500),
        None,
    ));
    assert!(matches!(error, NetworkClientError::Transport(_)));
    server.join().unwrap();
}
