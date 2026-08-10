#![cfg(windows)]

use std::collections::HashSet;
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
use std::time::Duration;
use std::time::SystemTime;
use std::time::UNIX_EPOCH;

use mio::Events;
use mio::Interest;
use mio::Poll;
use mio::Token;
use mio::net::TcpStream as MioTcpStream;
use yddr::DiagnosticManagerConfig;
use yddr::DiagnosticProvider;
use yddr::ProcessEvent;
use yddr::ProcessObserver;
use yddr::ProcessObserverConfig;
use yddr::RecorderConfig;
use yddr::SessionStoreLimits;
use yddr::StackReport;
use yddr::WinApiCoverageReport;
use yddr::WinApiDomain;
use yddr::WinApiId;
use yddr::WinApiObserver;
use yddr::WinApiObserverState;
use yddr::decode_process_event;
use yddr::decode_winapi_event;
use yddr::install_process_session_manager;
use yddr::read_session;
use yddr::winapi_aggregate_outcome;
use yddr::winapi_event_flag;

static NEXT_DIRECTORY: AtomicU64 = AtomicU64::new(1);

const SOCKET_ERROR: i32 = -1;
const INVALID_SOCKET: usize = usize::MAX;
const READINESS_CYCLES: u64 = 2_048;
const ERROR_INVALID_DATA: u32 = 13;

#[link(name = "Ws2_32")]
unsafe extern "system" {
    #[link_name = "recv"]
    fn winsock_recv(socket: usize, buffer: *mut u8, length: i32, flags: i32) -> i32;
    #[link_name = "send"]
    fn winsock_send(socket: usize, buffer: *const u8, length: i32, flags: i32) -> i32;
}

#[link(name = "Kernel32")]
unsafe extern "system" {
    fn DeviceIoControl(
        handle: *mut std::ffi::c_void,
        control_code: u32,
        input: *mut std::ffi::c_void,
        input_bytes: u32,
        output: *mut std::ffi::c_void,
        output_bytes: u32,
        bytes_returned: *mut u32,
        overlapped: *mut std::ffi::c_void,
    ) -> i32;
    fn GetModuleHandleW(name: *const u16) -> *mut std::ffi::c_void;
    fn GetProcAddress(
        module: *mut std::ffi::c_void,
        name: *const std::ffi::c_char,
    ) -> *mut std::ffi::c_void;
    fn Sleep(milliseconds: u32);
    fn GetLastError() -> u32;
    fn SetLastError(error: u32);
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
    let process = Arc::new(
        ProcessObserver::new(
            ProcessObserverConfig::new(
                Duration::from_millis(20),
                Duration::from_millis(40),
                Duration::from_millis(100),
            )
            .expect("process observer config"),
        )
        .expect("process observer"),
    );
    let recorder = RecorderConfig::default()
        .with_batch_limits(64, 64 * 1024)
        .with_store_limits(SessionStoreLimits::new(
            64 * 1024,
            128 * 1024,
            16 * 1024,
            64 * 1024,
            64 * 1024 * 1024,
            100_000,
        ));
    let manager = install_process_session_manager(
        DiagnosticManagerConfig::new(&root, "winapi-native-probe").with_recorder_config(recorder),
        vec![
            process as Arc<dyn DiagnosticProvider>,
            observer.clone() as Arc<dyn DiagnosticProvider>,
        ],
    )
    .expect("install process diagnostic manager");
    let info = manager
        .start()
        .expect("start integrated diagnostic session");

    exercise_dynamic_resolution();
    exercise_tcp_send_and_receive();
    exercise_mio_afd_poll_cancellation();
    exercise_mio_readiness_pressure();
    exercise_wait_aggregation();
    exercise_event_capacity();
    exercise_yumedisk_device_commands();
    exercise_terminal_socket_error();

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
    let statistics = readback
        .manifest
        .statistics
        .as_ref()
        .expect("integrated session statistics");
    assert!(statistics.event_capacity_reached);
    assert!(statistics.recorder.dropped_capacity > 0);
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
        ) && event.domain == WinApiDomain::NETWORK
    }));
    const AFD_POLL: u32 = 0x00012024;
    const YUMEDISK_APP_COMMAND: u32 = 0x00222402;
    const STATUS_CANCELLED: i32 = 0xC0000120_u32 as i32;
    let afd_submissions: HashSet<_> = events
        .iter()
        .filter(|event| {
            event.api == WinApiId::NT_DEVICE_IO_CONTROL_FILE
                && event.control_code == AFD_POLL
                && event.flags & winapi_event_flag::PENDING != 0
                && event.correlation_id != 0
        })
        .map(|event| event.correlation_id)
        .collect();
    assert!(
        !afd_submissions.is_empty(),
        "Mio did not submit a pending IOCTL_AFD_POLL"
    );
    for command in [6, 0xDEADBEEF] {
        assert!(events.iter().any(|event| {
            event.api == WinApiId::DEVICE_IO_CONTROL
                && event.control_code == YUMEDISK_APP_COMMAND
                && event.device_command == command
                && event.flags & winapi_event_flag::DEVICE_COMMAND != 0
        }));
    }
    assert!(
        events.iter().any(|event| {
            event.api == WinApiId::NT_CANCEL_IO_FILE_EX
                && event.related_api == WinApiId::NT_DEVICE_IO_CONTROL_FILE
                && event.control_code == AFD_POLL
                && afd_submissions.contains(&event.correlation_id)
                && event.flags & winapi_event_flag::EXPECTED != 0
                && event.flags & winapi_event_flag::INCIDENT_START == 0
        }),
        "Mio AFD cancellation was not correlated as an expected result"
    );
    assert!(
        events.iter().any(|event| {
            event.api == WinApiId::GET_QUEUED_COMPLETION_STATUS_EX
                && event.related_api == WinApiId::NT_DEVICE_IO_CONTROL_FILE
                && event.control_code == AFD_POLL
                && event.raw_error == STATUS_CANCELLED
                && afd_submissions.contains(&event.correlation_id)
                && event.flags & winapi_event_flag::EXPECTED != 0
                && event.flags & winapi_event_flag::INCIDENT_START == 0
        }),
        "Mio AFD STATUS_CANCELLED completion was not correlated as expected"
    );
    assert!(
        aggregate_calls(&events, WinApiId::RECV, winapi_aggregate_outcome::SUCCESS)
            >= READINESS_CYCLES,
        "successful readiness recv calls were not aggregated"
    );
    assert!(
        aggregate_calls(
            &events,
            WinApiId::RECV,
            winapi_aggregate_outcome::WOULD_BLOCK,
        ) >= READINESS_CYCLES,
        "WouldBlock readiness recv calls were not aggregated"
    );
    assert!(
        aggregate_calls(
            &events,
            WinApiId::NT_DEVICE_IO_CONTROL_FILE,
            winapi_aggregate_outcome::PENDING,
        ) > 0,
        "pending AFD polls were not aggregated"
    );
    assert!(
        aggregate_calls(
            &events,
            WinApiId::GET_QUEUED_COMPLETION_STATUS_EX,
            winapi_aggregate_outcome::SUCCESS,
        ) > 0,
        "successful AFD IOCP completions were not aggregated"
    );
    let readiness_details = events
        .iter()
        .filter(|event| {
            matches!(
                event.api,
                WinApiId::RECV
                    | WinApiId::WSA_GET_LAST_ERROR
                    | WinApiId::NT_DEVICE_IO_CONTROL_FILE
                    | WinApiId::NT_CANCEL_IO_FILE_EX
                    | WinApiId::GET_QUEUED_COMPLETION_STATUS_EX
            ) && event.flags & winapi_event_flag::SAMPLED != 0
        })
        .count();
    assert!(
        readiness_details < 64,
        "readiness detail sampling was not bounded: {readiness_details}"
    );
    assert!(
        events
            .iter()
            .filter(|event| {
                matches!(event.api, WinApiId::RECV | WinApiId::WSA_GET_LAST_ERROR)
                    && event.raw_error == 10_035
            })
            .all(|event| event.flags & winapi_event_flag::STACK == 0),
        "benign WouldBlock events unexpectedly captured stacks"
    );
    assert!(
        events.iter().any(|event| {
            event.api == WinApiId::RECV
                && event.flags & winapi_event_flag::FAILED != 0
                && event.flags & winapi_event_flag::AGGREGATE == 0
                && event.flags & winapi_event_flag::STACK != 0
                && event.raw_error != 10_035
        }),
        "terminal recv failure was aggregated or lost its stack"
    );
    assert!(
        events
            .iter()
            .filter(|event| {
                event.api == WinApiId::SLEEP && event.flags & winapi_event_flag::AGGREGATE != 0
            })
            .map(|event| event.object)
            .sum::<u64>()
            >= 4_096,
        "high-frequency Sleep calls were not preserved as bounded aggregate events"
    );
    assert!(events.iter().any(|event| {
        event.api == WinApiId::SLEEP && event.flags & winapi_event_flag::SAMPLED != 0
    }));
    let coverage = WinApiCoverageReport::from_session(&readback)
        .expect("build persisted WinAPI coverage report");
    let rendered_coverage = coverage.render();
    assert!(coverage.hooked > 0);
    assert!(coverage.excluded > 0);
    assert!(coverage.dynamic > 0);
    assert_eq!(coverage.unknown, 0, "{rendered_coverage}");
    assert_eq!(coverage.failed, 0, "{rendered_coverage}");
    assert!(coverage.entries.iter().any(|entry| {
        entry.function.eq_ignore_ascii_case("recv")
            && entry.coverage.classification == 1
            && entry.coverage.domain == WinApiDomain::NETWORK
    }));
    for (function, domain) in [
        ("CancelIo", WinApiDomain::FILE_DEVICE),
        ("ReadFile", WinApiDomain::FILE_DEVICE),
        ("NtReadFile", WinApiDomain::FILE_DEVICE),
        ("WaitForSingleObject", WinApiDomain::WAIT_SYNC),
        ("CreateThread", WinApiDomain::THREAD_PROCESS),
    ] {
        assert!(
            coverage.entries.iter().any(|entry| {
                entry.function.eq_ignore_ascii_case(function)
                    && entry.coverage.classification == 1
                    && entry.coverage.domain == domain
            }),
            "missing hooked coverage for {function}: {rendered_coverage}"
        );
    }
    assert!(rendered_coverage.contains("classification=hooked"));
    assert!(
        readback
            .dictionary
            .records
            .iter()
            .any(|record| record.kind() == 3),
        "failed socket call did not persist its stack dictionary"
    );
    assert!(
        readback
            .event_files
            .iter()
            .flat_map(|file| &file.events)
            .any(|event| matches!(
                decode_process_event(event),
                Ok(Some(ProcessEvent::ResourceSample(_)))
            ))
    );
    let process_thread_ids: HashSet<_> = readback
        .event_files
        .iter()
        .flat_map(|file| &file.events)
        .filter(|event| matches!(decode_process_event(event), Ok(Some(_))))
        .map(|event| event.header.thread_id)
        .collect();
    assert!(
        process_thread_ids.iter().all(|thread_id| *thread_id != 0),
        "process provider events must carry the sampler thread id"
    );
    assert!(
        readback
            .event_files
            .iter()
            .flat_map(|file| &file.events)
            .filter(|event| decode_winapi_event(event).is_ok_and(|decoded| decoded.is_some()))
            .all(|event| !process_thread_ids.contains(&event.header.thread_id)),
        "the WinAPI observer recursively recorded the diagnostic sampler thread"
    );
    let stacks =
        StackReport::from_session(&readback).expect("resolve native stack/module timeline");
    assert!(stacks.issues.is_empty(), "{:?}", stacks.issues);
    assert!(!stacks.modules.is_empty());
    assert!(!stacks.module_intervals.is_empty());
    assert!(stacks.event_stacks.iter().any(|stack| {
        stack
            .frames
            .iter()
            .any(|frame| frame.module_id.is_some() && frame.relative_virtual_address.is_some())
    }));

    fs::remove_dir_all(root).expect("remove integrated probe directory");
}

fn exercise_event_capacity() {
    for _ in 0..2_000 {
        // Keep this capacity test on a nonzero error-domain detail. Successful GetLastError is
        // deliberately aggregated because real driver loops call it after every normal I/O.
        unsafe {
            SetLastError(ERROR_INVALID_DATA);
            assert_eq!(GetLastError(), ERROR_INVALID_DATA);
        }
    }
}

fn exercise_yumedisk_device_commands() {
    const YUMEDISK_APP_COMMAND: u32 = 0x00222402;
    const ERROR_INVALID_HANDLE: u32 = 6;
    for command in [6_u32, 0xDEADBEEF] {
        let mut header = [0_u8; 48];
        header[4..8].copy_from_slice(&command.to_le_bytes());
        let mut returned = 0_u32;
        // SAFETY: the fixed input header and output count remain writable/readable for the call.
        let result = unsafe {
            DeviceIoControl(
                usize::MAX as *mut std::ffi::c_void,
                YUMEDISK_APP_COMMAND,
                header.as_mut_ptr().cast(),
                header.len() as u32,
                std::ptr::null_mut(),
                0,
                &mut returned,
                std::ptr::null_mut(),
            )
        };
        assert_eq!(result, 0);
        // SAFETY: GetLastError has no arguments.
        assert_eq!(unsafe { GetLastError() }, ERROR_INVALID_HANDLE);
    }
}

fn aggregate_calls(events: &[yddr::WinApiEvent], api: WinApiId, outcome: u32) -> u64 {
    events
        .iter()
        .filter(|event| {
            event.api == api
                && event.flags & winapi_event_flag::AGGREGATE != 0
                && event.control_code == outcome
        })
        .map(|event| event.object)
        .sum()
}

fn exercise_wait_aggregation() {
    for _ in 0..4_096 {
        // SAFETY: Sleep has no pointer arguments and zero milliseconds only yields the thread.
        unsafe { Sleep(0) };
    }
    std::thread::sleep(Duration::from_millis(1_200));
}

fn exercise_dynamic_resolution() {
    let wide: Vec<u16> = "ws2_32.dll".encode_utf16().chain(Some(0)).collect();
    // SAFETY: both names are NUL-terminated and ws2_32 is loaded by the probe process.
    let resolved = unsafe {
        let module = GetModuleHandleW(wide.as_ptr());
        assert!(!module.is_null());
        GetProcAddress(module, c"recv".as_ptr())
    };
    assert!(!resolved.is_null());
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

fn exercise_mio_afd_poll_cancellation() {
    let listener = TcpListener::bind(("127.0.0.1", 0)).expect("bind Mio loopback listener");
    let address = listener.local_addr().expect("Mio listener address");
    let client = TcpStream::connect(address).expect("connect Mio probe client");
    let (server, _) = listener.accept().expect("accept Mio probe connection");
    client
        .set_nonblocking(true)
        .expect("enable Mio client nonblocking mode");
    let mut client = MioTcpStream::from_std(client);
    let mut poll = Poll::new().expect("create Mio poll");
    poll.registry()
        .register(&mut client, Token(7), Interest::READABLE)
        .expect("register Mio readable interest");
    let mut events = Events::with_capacity(8);
    poll.poll(&mut events, Some(Duration::from_millis(5)))
        .expect("submit pending Mio AFD poll");
    poll.registry()
        .reregister(
            &mut client,
            Token(7),
            Interest::READABLE.add(Interest::WRITABLE),
        )
        .expect("reregister Mio writable interest");
    poll.poll(&mut events, Some(Duration::from_millis(100)))
        .expect("drain cancelled Mio AFD poll");
    drop(server);
}

fn exercise_mio_readiness_pressure() {
    let listener = TcpListener::bind(("127.0.0.1", 0)).expect("bind readiness listener");
    let address = listener.local_addr().expect("readiness listener address");
    let client = TcpStream::connect(address).expect("connect readiness client");
    let (mut server, _) = listener.accept().expect("accept readiness connection");
    server.set_nodelay(true).expect("disable readiness Nagle");
    client
        .set_nonblocking(true)
        .expect("enable readiness nonblocking mode");
    let mut client = MioTcpStream::from_std(client);
    let mut poll = Poll::new().expect("create readiness poll");
    poll.registry()
        .register(&mut client, Token(11), Interest::READABLE)
        .expect("register readiness client");
    let mut events = Events::with_capacity(8);
    let mut byte = [0_u8; 1];
    for cycle in 0..READINESS_CYCLES {
        server
            .write_all(&[(cycle & 0xff) as u8])
            .expect("write readiness byte");
        let mut readable = false;
        for _ in 0..4 {
            poll.poll(&mut events, Some(Duration::from_secs(1)))
                .expect("poll readiness event");
            if events
                .iter()
                .any(|event| event.token() == Token(11) && event.is_readable())
            {
                readable = true;
                break;
            }
        }
        assert!(readable, "readiness cycle {cycle} did not become readable");
        assert_eq!(client.read(&mut byte).expect("read readiness byte"), 1);
        assert_eq!(byte[0], (cycle & 0xff) as u8);
        assert_eq!(
            client
                .read(&mut byte)
                .expect_err("drained readiness socket must WouldBlock")
                .kind(),
            std::io::ErrorKind::WouldBlock
        );
    }
}

fn exercise_terminal_socket_error() {
    let mut byte = [0_u8; 1];
    // SAFETY: INVALID_SOCKET is intentionally used to verify that a real Winsock failure remains
    // a detailed event; Winsock does not dereference the provided buffer for an invalid socket.
    assert_eq!(
        unsafe { winsock_recv(INVALID_SOCKET, byte.as_mut_ptr(), byte.len() as i32, 0) },
        SOCKET_ERROR
    );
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
