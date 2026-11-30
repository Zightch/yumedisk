//! Transport client tests.

use super::MAX_FRAME_PAYLOAD_BYTES;
use super::Outbound;
use super::OutboundFrame;
use super::TransportClient;
use super::TransportDiagnosticSnapshot;
use super::TransportEndpoint;
use super::TransportError;
use super::configure_stream_for_transport;
use super::monotonic_micros;
use super::read_frame_into;
use super::write_frame;
use mio::Waker;
use rustls::ClientConfig;
use rustls::ClientConnection;
use rustls::RootCertStore;
use rustls::ServerConfig;
use rustls::ServerConnection;
use rustls::StreamOwned;
use rustls::pki_types::CertificateDer;
use rustls::pki_types::PrivateKeyDer;
use rustls::pki_types::PrivatePkcs8KeyDer;
use rustls::pki_types::ServerName;
use std::collections::VecDeque;
use std::io::Cursor;
use std::io::Read;
use std::net::{TcpListener, TcpStream};
use std::sync::Arc;
use std::sync::Mutex;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::Ordering;
use std::sync::mpsc;
use std::thread;
use std::time::Duration;
use std::time::Instant;

const TEST_CERT_DER_HEX: &str = concat!(
    "3082012e3081d5a003020102020101300a06082a8648ce3d040302301431123010",
    "06035504030c096c6f63616c686f7374301e170d3230303130313030303030305a",
    "170d3430303130313030303030305a30143112301006035504030c096c6f63616c",
    "686f73743059301306072a8648ce3d020106082a8648ce3d030107034200047dac",
    "766c350a3c50e96c374686fbfd4094ebe05c27ecd513a9b4aa23b9e7758a62ad",
    "51382c120b58537d856a5377218d8d11ea4882bfacc24cc548e03ba9a7b6a318",
    "301630140603551d11040d300b82096c6f63616c686f7374300a06082a8648ce3d",
    "04030203480030450220254c6d91d2cb882810c2e2ade2330070247202f77d8bdd",
    "a28ae13b4785546616022100f95bbc40929814df9b1c61d86b67b29ad3b2f0aa",
    "687c31250d600b3e3de3df0f",
);
const TEST_KEY_DER_HEX: &str = concat!(
    "308187020100301306072a8648ce3d020106082a8648ce3d030107046d306b0201",
    "010420e6ae9fad547c26411d28eb6c82cadef02fd3d17de7879d89d97a54487503",
    "4e73a144034200047dac766c350a3c50e96c374686fbfd4094ebe05c27ecd513a9",
    "b4aa23b9e7758a62ad51382c120b58537d856a5377218d8d11ea4882bfacc24cc",
    "548e03ba9a7b6",
);

fn decode_hex(value: &str) -> Vec<u8> {
    value
        .as_bytes()
        .chunks_exact(2)
        .map(|pair| {
            let pair = std::str::from_utf8(pair).expect("test DER hex should be UTF-8");
            u8::from_str_radix(pair, 16).expect("test DER hex should be valid")
        })
        .collect()
}

#[derive(Default)]
struct TestOutbound {
    queue: Mutex<VecDeque<OutboundFrame>>,
    closed: AtomicBool,
    waker: Mutex<Option<Arc<Waker>>>,
}

impl TestOutbound {
    fn send(&self, payload: Vec<u8>) -> Result<(), TransportError> {
        let mut queue = self.queue.lock().expect("test outbound poisoned");
        if queue.len() >= 64 {
            return Err(TransportError::QueueTimeout);
        }
        queue.push_back(OutboundFrame {
            payload,
            enqueued_micros: monotonic_micros(),
            priority: 3,
            completion: None,
        });
        if let Some(waker) = self.waker.lock().expect("test waker poisoned").as_ref() {
            let _ = waker.wake();
        }
        Ok(())
    }

    fn depth(&self) -> usize {
        self.queue.lock().expect("test outbound poisoned").len()
    }
}

impl Outbound for TestOutbound {
    fn try_next(&self) -> Option<OutboundFrame> {
        self.queue
            .lock()
            .expect("test outbound poisoned")
            .pop_front()
    }

    fn is_closed(&self) -> bool {
        self.closed.load(Ordering::Acquire)
    }

    fn close(&self) {
        self.closed.store(true, Ordering::Release);
    }

    fn attach_waker(&self, waker: Arc<Waker>) {
        *self.waker.lock().expect("test waker poisoned") = Some(waker);
    }

    fn fill_diagnostics(&self, snapshot: &mut TransportDiagnosticSnapshot) {
        snapshot.queue_available = true;
        snapshot.normal_queue_depth = self.depth() as u32;
    }
}

fn test_tls_configs() -> (ClientConfig, ServerConfig) {
    let certificate = CertificateDer::from(decode_hex(TEST_CERT_DER_HEX));
    let private_key = PrivateKeyDer::Pkcs8(PrivatePkcs8KeyDer::from(decode_hex(TEST_KEY_DER_HEX)));
    let server = ServerConfig::builder_with_protocol_versions(&[
        &rustls::version::TLS13,
        &rustls::version::TLS12,
    ])
    .with_no_client_auth()
    .with_single_cert(vec![certificate.clone()], private_key)
    .expect("test TLS server config");
    let mut roots = RootCertStore::empty();
    roots.add(certificate).expect("add test TLS root");
    let client = ClientConfig::builder_with_protocol_versions(&[
        &rustls::version::TLS13,
        &rustls::version::TLS12,
    ])
    .with_root_certificates(roots)
    .with_no_client_auth();
    (client, server)
}

#[test]
fn write_frame_encodes_payload_size_minus_one() {
    let mut bytes = Vec::new();
    write_frame(&mut bytes, b"abc").expect("write_frame should succeed");
    assert_eq!(bytes, vec![0x00, 0x00, 0x00, 0x02, b'a', b'b', b'c']);
}

#[test]
fn frame_round_trip_accepts_max_payload() {
    let payload = vec![0x5a; MAX_FRAME_PAYLOAD_BYTES];
    let mut bytes = Vec::new();
    write_frame(&mut bytes, &payload).expect("write max frame should succeed");
    let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
    let decoded = read_frame_into(&mut std::io::Cursor::new(bytes), &mut buffer)
        .expect("read max frame should succeed");
    assert_eq!(decoded, payload.as_slice());
}

#[test]
fn write_frame_rejects_oversized_payload() {
    let payload = vec![0u8; MAX_FRAME_PAYLOAD_BYTES + 1];
    let error = write_frame(&mut Vec::new(), &payload).expect_err("oversized frame should fail");
    assert!(matches!(error, TransportError::PayloadOutOfRange { .. }));
}

#[test]
fn read_frame_into_decodes_payload() {
    let mut bytes = Cursor::new(vec![0x00, 0x00, 0x00, 0x02, b'a', b'b', b'c']);
    let mut buffer = [0u8; 16];
    let payload = read_frame_into(&mut bytes, &mut buffer).expect("read_frame_into should succeed");
    assert_eq!(payload, b"abc");
}

#[test]
fn read_frame_into_rejects_small_buffer() {
    let mut bytes = Cursor::new(vec![0x00, 0x00, 0x00, 0x02, b'a', b'b', b'c']);
    let mut buffer = [0u8; 2];
    let error = read_frame_into(&mut bytes, &mut buffer).expect_err("read_frame_into should fail");
    match error {
        TransportError::BufferTooSmall { provided, required } => {
            assert_eq!(provided, 2);
            assert_eq!(required, 3);
        }
        other => panic!("unexpected error: {}", other),
    }
}

#[test]
fn transport_client_runs_framed_send_and_receive_loops() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local_addr should succeed");

    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        write_frame(&mut stream, b"server-ready").expect("server write should succeed");

        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
        let first = read_frame_into(&mut stream, &mut buffer)
            .expect("server read first frame should succeed")
            .to_vec();
        assert_eq!(first, b"client-one");
        write_frame(&mut stream, b"ack-one").expect("server ack-one should succeed");

        let second = read_frame_into(&mut stream, &mut buffer)
            .expect("server read second frame should succeed")
            .to_vec();
        assert_eq!(second, b"client-two");
        write_frame(&mut stream, b"ack-two").expect("server ack-two should succeed");
    });

    let transport = TransportClient::new(TransportEndpoint::new(address.to_string()));
    let outbound = Arc::new(TestOutbound::default());
    transport
        .connect(Arc::clone(&outbound) as Arc<dyn Outbound>)
        .expect("connect should succeed");

    let ready = transport
        .recv_payload()
        .expect("client should receive ready");
    assert_eq!(ready, b"server-ready");

    outbound
        .send(b"client-one".to_vec())
        .expect("client first send should succeed");
    let ack_one = transport
        .recv_payload()
        .expect("client should receive ack-one");
    assert_eq!(ack_one, b"ack-one");

    outbound
        .send(b"client-two".to_vec())
        .expect("client second send should succeed");
    let ack_two = transport
        .recv_payload()
        .expect("client should receive ack-two");
    assert_eq!(ack_two, b"ack-two");

    transport.close().expect("close should succeed");
    server.join().expect("server thread should join");
}

#[test]
fn transport_client_serializes_concurrent_recv_payload_consumers() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local address");
    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        write_frame(&mut stream, b"first-inbound").expect("write first inbound");
        write_frame(&mut stream, b"second-inbound").expect("write second inbound");
        let mut closed = [0u8; 1];
        let _ = stream.read(&mut closed);
    });

    let transport = Arc::new(TransportClient::new(TransportEndpoint::new(
        address.to_string(),
    )));
    let outbound = Arc::new(TestOutbound::default());
    transport
        .connect(Arc::clone(&outbound) as Arc<dyn Outbound>)
        .expect("connect should succeed");

    let first_transport = Arc::clone(&transport);
    let first = thread::spawn(move || first_transport.recv_payload());
    let second_transport = Arc::clone(&transport);
    let second = thread::spawn(move || second_transport.recv_payload());

    let first_payload = first
        .join()
        .expect("first receiver should join")
        .expect("first receiver should get payload");
    let second_payload = second
        .join()
        .expect("second receiver should join")
        .expect("second receiver should get payload");

    let mut received = vec![first_payload, second_payload];
    received.sort();
    assert_eq!(
        received,
        vec![b"first-inbound".to_vec(), b"second-inbound".to_vec()]
    );

    transport.close().expect("close transport");
    server.join().expect("server should join");
}

#[test]
fn transport_client_wakes_idle_readiness_driver_for_outbound_frame() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local address");
    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
        let payload = read_frame_into(&mut stream, &mut buffer)
            .expect("server should receive late outbound frame")
            .to_vec();
        assert_eq!(payload, b"late-outbound");
        write_frame(&mut stream, b"late-ack").expect("server should write ack");
    });

    let transport = TransportClient::new(TransportEndpoint::new(address.to_string()));
    let outbound = Arc::new(TestOutbound::default());
    transport
        .connect(Arc::clone(&outbound) as Arc<dyn Outbound>)
        .expect("connect should succeed");
    thread::sleep(Duration::from_millis(50));
    let started = Instant::now();
    outbound
        .send(b"late-outbound".to_vec())
        .expect("late frame should enqueue");
    let response = transport.recv_payload().expect("late ack should arrive");
    assert_eq!(response, b"late-ack");
    assert!(started.elapsed() < Duration::from_secs(1));

    transport.close().expect("close transport");
    server.join().expect("server should join");
}

#[test]
fn transport_client_reads_while_normal_output_is_backpressured() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local address");
    let (send_inbound_tx, send_inbound_rx) = mpsc::channel();
    let (stop_server_tx, stop_server_rx) = mpsc::channel();
    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        send_inbound_rx
            .recv_timeout(Duration::from_secs(3))
            .expect("client output should become backpressured");
        write_frame(&mut stream, b"inbound-under-backpressure")
            .expect("server should write inbound frame");
        let _ = stop_server_rx.recv_timeout(Duration::from_secs(3));
    });

    let transport = Arc::new(TransportClient::new(TransportEndpoint::new(
        address.to_string(),
    )));
    let outbound = Arc::new(TestOutbound::default());
    transport
        .connect(Arc::clone(&outbound) as Arc<dyn Outbound>)
        .expect("connect should succeed");

    let producer_outbound = Arc::clone(&outbound);
    let producer = thread::spawn(move || {
        let payload = vec![0x5a; MAX_FRAME_PAYLOAD_BYTES];
        loop {
            if producer_outbound.send(payload.clone()).is_err() {
                return;
            }
        }
    });

    let queue_deadline = Instant::now() + Duration::from_secs(3);
    loop {
        let normal_len = outbound.depth();
        if normal_len == 64 {
            break;
        }
        if Instant::now() >= queue_deadline {
            transport.close().expect("close transport after timeout");
            let _ = stop_server_tx.send(());
            producer.join().expect("producer should join");
            server.join().expect("server should join");
            panic!("normal output queue did not become backpressured");
        }
        thread::yield_now();
    }

    let (receive_done_tx, receive_done_rx) = mpsc::channel();
    let receiver_transport = Arc::clone(&transport);
    let receiver = thread::spawn(move || {
        let _ = receive_done_tx.send(receiver_transport.recv_payload());
    });
    send_inbound_tx
        .send(())
        .expect("trigger server inbound frame");
    let result = receive_done_rx.recv_timeout(Duration::from_secs(1));

    transport.close().expect("close transport");
    let _ = stop_server_tx.send(());
    producer.join().expect("producer should join");
    receiver.join().expect("receiver should join");
    server.join().expect("server should join");

    match result {
        Ok(Ok(payload)) => assert_eq!(payload, b"inbound-under-backpressure"),
        Ok(Err(error)) => panic!("transport failed before receiving inbound frame: {error}"),
        Err(_) => panic!("inbound frame was starved behind backpressured normal output"),
    }
}

#[test]
fn transport_client_runs_idle_readiness_driver_over_tls() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local address");
    let (client_config, server_config) = test_tls_configs();
    let server = thread::spawn(move || {
        let (stream, _) = listener.accept().expect("accept should succeed");
        stream
            .set_read_timeout(Some(Duration::from_secs(2)))
            .expect("set server read timeout");
        stream
            .set_write_timeout(Some(Duration::from_secs(2)))
            .expect("set server write timeout");
        let tls_connection =
            ServerConnection::new(Arc::new(server_config)).expect("server TLS connection");
        let mut tls_stream = StreamOwned::new(tls_connection, stream);
        let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
        let payload = read_frame_into(&mut tls_stream, &mut buffer)
            .expect("server should receive late TLS frame")
            .to_vec();
        assert_eq!(payload, b"late-tls-one");
        let payload = read_frame_into(&mut tls_stream, &mut buffer)
            .expect("server should receive second TLS frame")
            .to_vec();
        assert_eq!(payload, b"late-tls-two");
        write_frame(&mut tls_stream, b"late-tls-ack").expect("server should write TLS ack");
    });

    let mut stream = TcpStream::connect(address).expect("connect should succeed");
    stream
        .set_read_timeout(Some(Duration::from_secs(2)))
        .expect("set client handshake read timeout");
    stream
        .set_write_timeout(Some(Duration::from_secs(2)))
        .expect("set client handshake write timeout");
    let server_name = ServerName::try_from("localhost").expect("test server name");
    let mut tls_connection =
        ClientConnection::new(Arc::new(client_config), server_name).expect("client TLS connection");
    while tls_connection.is_handshaking() {
        tls_connection
            .complete_io(&mut stream)
            .expect("client TLS handshake should complete");
    }

    let transport = TransportClient::new(TransportEndpoint::new(address.to_string()));
    let outbound = Arc::new(TestOutbound::default());
    transport
        .connect_with_tls_stream(
            tls_connection,
            stream,
            Arc::clone(&outbound) as Arc<dyn Outbound>,
        )
        .expect("attach TLS stream");
    thread::sleep(Duration::from_millis(50));
    let started = Instant::now();
    outbound
        .send(b"late-tls-one".to_vec())
        .expect("first late TLS frame should enqueue");
    outbound
        .send(b"late-tls-two".to_vec())
        .expect("second late TLS frame should enqueue");
    let response = transport
        .recv_payload()
        .expect("late TLS ack should arrive");
    assert_eq!(response, b"late-tls-ack");
    assert!(started.elapsed() < Duration::from_secs(1));

    transport.close().expect("close TLS transport");
    server.join().expect("TLS server should join");
}

#[test]
fn transport_configuration_uses_nonblocking_socket_without_io_timeouts() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local address");
    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        let mut closed = [0u8; 1];
        let _ = stream.read(&mut closed);
    });
    let mut stream = TcpStream::connect(address).expect("connect should succeed");
    stream
        .set_read_timeout(Some(Duration::from_millis(25)))
        .expect("set initial read timeout");
    stream
        .set_write_timeout(Some(Duration::from_millis(25)))
        .expect("set initial write timeout");

    configure_stream_for_transport(&stream).expect("configure transport stream");

    assert_eq!(stream.read_timeout().expect("read timeout"), None);
    assert_eq!(stream.write_timeout().expect("write timeout"), None);
    let started = Instant::now();
    let error = stream
        .read(&mut [0u8; 1])
        .expect_err("idle nonblocking read should not wait");
    assert_eq!(error.kind(), std::io::ErrorKind::WouldBlock);
    assert!(started.elapsed() < Duration::from_secs(1));

    drop(stream);
    server.join().expect("server should join");
}

#[test]
fn transport_client_can_attach_a_preconnected_stream() {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
    let address = listener.local_addr().expect("local addr should succeed");

    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().expect("accept should succeed");
        write_frame(&mut stream, b"attached").expect("server write should succeed");
    });

    let transport = TransportClient::new(TransportEndpoint::new(address.to_string()));
    let stream = transport.open_stream().expect("open_stream should succeed");
    let outbound = Arc::new(TestOutbound::default());
    transport
        .connect_with_stream(stream, Arc::clone(&outbound) as Arc<dyn Outbound>)
        .expect("connect_with_stream should succeed");

    let payload = transport
        .recv_payload()
        .expect("recv payload should succeed");
    assert_eq!(payload, b"attached");

    transport.close().expect("close should succeed");
    server.join().expect("server should join");
}
