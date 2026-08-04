#![cfg(windows)]

use std::fs;
use std::io::Read;
use std::io::Write;
use std::net::TcpListener;
use std::net::TcpStream;
use std::os::windows::io::AsRawSocket;
use std::path::PathBuf;
use std::sync::Arc;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::Ordering;
use std::time::SystemTime;
use std::time::UNIX_EPOCH;

use yddr::DiagnosticManagerConfig;
use yddr::DiagnosticProvider;
use yddr::WinApiId;
use yddr::WinApiObserver;
use yddr::WinApiObserverState;
use yddr::decode_winapi_event;
use yddr::install_process_session_manager;
use yddr::read_session;

static NEXT_DIRECTORY: AtomicU64 = AtomicU64::new(1);

const SOCKET_ERROR: i32 = -1;

#[link(name = "Ws2_32")]
unsafe extern "system" {
    #[link_name = "recv"]
    fn winsock_recv(socket: usize, buffer: *mut u8, length: i32, flags: i32) -> i32;
    #[link_name = "send"]
    fn winsock_send(socket: usize, buffer: *const u8, length: i32, flags: i32) -> i32;
}

#[test]
fn native_observer_events_cross_the_rust_provider_and_store_boundary() {
    let Some(dll_path) = std::env::var_os("YDDR_WINAPI_TEST_DLL").map(PathBuf::from) else {
        eprintln!("YDDR_WINAPI_TEST_DLL is not set; skipping built-DLL integration probe");
        return;
    };
    assert!(dll_path.is_file(), "test DLL is missing: {dll_path:?}");
    let root = unique_test_root();
    let observer = WinApiObserver::load(&dll_path).expect("load native WinAPI observer");
    assert_eq!(
        observer.status().expect("initial native status").state,
        WinApiObserverState::Initialized
    );
    let provider: Arc<dyn DiagnosticProvider> = observer.clone();
    let manager = install_process_session_manager(
        DiagnosticManagerConfig::new(&root, "winapi-native-probe"),
        vec![provider],
    )
    .expect("install process diagnostic manager");
    let info = manager
        .start()
        .expect("start integrated diagnostic session");

    exercise_tcp_send_and_receive();

    manager.stop().expect("stop integrated diagnostic session");
    let native = observer.status().expect("stopped native status");
    assert_eq!(native.state, WinApiObserverState::Initialized);
    assert_eq!(native.ring_depth, 0);
    assert_eq!(native.in_flight_hooks, 0);
    assert!(native.events_emitted > 0);
    manager
        .shutdown()
        .expect("shutdown integrated diagnostic manager");
    assert_eq!(
        observer.status().expect("shutdown native status").state,
        WinApiObserverState::Shutdown
    );

    let readback = read_session(&info.directory).expect("read integrated diagnostic session");
    assert!(readback.complete);
    let events: Vec<_> = readback
        .event_files
        .iter()
        .flat_map(|file| &file.events)
        .filter_map(|event| decode_winapi_event(event).expect("decode WinAPI event"))
        .collect();
    assert!(
        !events.is_empty(),
        "native provider produced no stored events"
    );
    assert!(events.iter().any(|event| {
        matches!(
            event.api,
            WinApiId::RECV | WinApiId::SEND | WinApiId::WSA_RECV | WinApiId::WSA_SEND
        )
    }));
    assert!(
        readback
            .dictionary
            .records
            .iter()
            .any(|record| record.kind() == 3),
        "failed socket call did not persist its stack dictionary"
    );

    fs::remove_dir_all(root).expect("remove integrated probe directory");
}

fn exercise_tcp_send_and_receive() {
    let listener = TcpListener::bind(("127.0.0.1", 0)).expect("bind loopback listener");
    let address = listener.local_addr().expect("listener address");
    let server = std::thread::Builder::new()
        .name("yddr-winapi-probe-server".to_string())
        .spawn(move || {
            let (mut stream, _) = listener.accept().expect("accept probe connection");
            let mut request = [0_u8; 4];
            stream.read_exact(&mut request).expect("read probe request");
            assert_eq!(&request, b"ping");
            stream.write_all(b"pong").expect("write probe response");
        })
        .expect("spawn probe server");
    let client = TcpStream::connect(address).expect("connect probe client");
    client
        .set_nonblocking(true)
        .expect("enable nonblocking probe read");
    let mut empty = [0_u8; 1];
    // SAFETY: the socket is live and the one-byte output buffer is writable for this call.
    let empty_result = unsafe {
        winsock_recv(
            client.as_raw_socket() as usize,
            empty.as_mut_ptr(),
            empty.len() as i32,
            0,
        )
    };
    assert_eq!(empty_result, SOCKET_ERROR);
    assert_eq!(
        std::io::Error::last_os_error().kind(),
        std::io::ErrorKind::WouldBlock
    );
    client
        .set_nonblocking(false)
        .expect("restore blocking probe socket");
    // SAFETY: the socket is live and the request bytes remain readable for the call.
    assert_eq!(
        unsafe { winsock_send(client.as_raw_socket() as usize, b"ping".as_ptr(), 4, 0,) },
        4
    );
    let mut response = [0_u8; 4];
    let mut received = 0;
    while received < response.len() {
        // SAFETY: the socket is live and the remaining response slice is writable.
        let result = unsafe {
            winsock_recv(
                client.as_raw_socket() as usize,
                response[received..].as_mut_ptr(),
                (response.len() - received) as i32,
                0,
            )
        };
        assert!(result > 0, "direct Winsock response read failed: {result}");
        received += result as usize;
    }
    assert_eq!(&response, b"pong");
    server.join().expect("join probe server");
}

fn unique_test_root() -> PathBuf {
    let sequence = NEXT_DIRECTORY.fetch_add(1, Ordering::Relaxed);
    let now = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .expect("test clock")
        .as_nanos();
    std::env::temp_dir().join(format!(
        "yddr-winapi-native-probe-{}-{now}-{sequence}",
        std::process::id()
    ))
}
