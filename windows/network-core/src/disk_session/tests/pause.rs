use super::*;
use crate::protocol_client::{
    SESSION_CLOSE_REASON_PROTOCOL_ERROR, SessionCloseNotice as CloseNotice, parse_header,
};
use ClientOperationCode::*;
use std::net::TcpStream;
use std::sync::mpsc;

fn setup() -> (Arc<DiskSession>, TcpStream) {
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let address = listener.local_addr().unwrap();
    let accept = thread::spawn(move || {
        let (mut stream, _) = listener.accept().unwrap();
        stream
            .set_read_timeout(Some(Duration::from_secs(3)))
            .unwrap();
        expect_client_hello(&mut stream);
        stream
    });
    let connection = staged_connection(&format!("zydn://{address}"), 77);
    connection.connect().unwrap();
    connection.set_session_compact_version(77, 1);
    let session = DiskSession::new(connection, 77, default_runtime_config_handle()).unwrap();
    (Arc::new(session), accept.join().unwrap())
}

fn next(stream: &mut TcpStream, op: ClientOperationCode) -> ProtocolHeader {
    let mut buffer = vec![0; MAX_FRAME_PAYLOAD_BYTES];
    parse_header(&read_next_request(stream, &mut buffer, op)).unwrap()
}

fn respond(stream: &mut TcpStream, mut h: ProtocolHeader, status: ProtocolStatusCode, body: &[u8]) {
    h.flags = FLAG_RESPONSE;
    h.status_code = status;
    write_frame(stream, &h.encode(body)).unwrap();
}

fn close_reason(stream: &mut TcpStream) -> u16 {
    let mut buffer = vec![0; MAX_FRAME_PAYLOAD_BYTES];
    let deadline = std::time::Instant::now() + Duration::from_secs(3);
    loop {
        assert!(std::time::Instant::now() < deadline, "missing close notice");
        let frame = read_frame_into(stream, &mut buffer).unwrap();
        let h = parse_header(frame).unwrap();
        if h.op_code == ConnHeartbeat {
            respond(stream, h, ProtocolStatusCode::Ok, &[]);
            continue;
        }
        return CloseNotice::decode_notice(frame).unwrap().reason_code;
    }
}

fn switch(s: &Arc<DiskSession>) -> mpsc::Receiver<Result<u16, NetworkClientError>> {
    let (tx, rx) = mpsc::channel();
    let s = s.clone();
    thread::spawn(move || tx.send(s.renegotiate_compact(&[0])).unwrap());
    rx
}

#[test]
fn pause_ack_waits_for_local_decode_and_serializes_control() {
    let (session, mut stream) = setup();
    // The receive loop has delivered the response but its consumer still owns the guard.
    let mut decoding = session.io_gate.enter().unwrap();
    decoding.submitted();
    let first = switch(&session);
    let pause = next(&mut stream, SessionPause);
    let second = switch(&session);
    respond(&mut stream, pause, ProtocolStatusCode::Ok, &[]);
    // A complete heartbeat round trip also checks that the connection is
    // progressing while both control callers are waiting on this session.
    for _ in 0..2 {
        let mut buf = vec![0; MAX_FRAME_PAYLOAD_BYTES];
        let heartbeat = parse_header(read_frame_into(&mut stream, &mut buf).unwrap()).unwrap();
        assert_eq!(heartbeat.op_code, ConnHeartbeat);
        respond(&mut stream, heartbeat, ProtocolStatusCode::Ok, &[]);
    }
    assert_eq!(session.session_compact_version(), Some(1));
    drop(decoding);
    for (index, round) in [first, second].into_iter().enumerate() {
        for op in [CompactRenegotiate, SessionResume] {
            let req = next(&mut stream, op);
            let body: &[u8] = if op == CompactRenegotiate {
                &[0, 0, 1, 0, 0, 0]
            } else {
                &[]
            };
            respond(&mut stream, req, ProtocolStatusCode::Ok, body);
        }
        assert_eq!(round.recv_timeout(Duration::from_secs(2)).unwrap(), Ok(0));
        if index == 0 {
            let req = next(&mut stream, SessionPause);
            respond(&mut stream, req, ProtocolStatusCode::Ok, &[]);
        }
    }
    session.connection().close().unwrap();
}

#[test]
fn early_pause_ack_closes_only_affected_session() {
    let (session, mut stream) = setup();
    let conn = session.connection();
    conn.begin_session_open().unwrap();
    conn.finish_session_open(78).unwrap();
    let reader = session.clone();
    let read = thread::spawn(move || reader.read_at(0, &mut [0; 4]));
    let old = next(&mut stream, ReadAt);
    let result = switch(&session);
    let pause = next(&mut stream, SessionPause);
    respond(&mut stream, pause, ProtocolStatusCode::Ok, &[]);
    assert_eq!(
        close_reason(&mut stream),
        SESSION_CLOSE_REASON_PROTOCOL_ERROR
    );
    assert!(
        result
            .recv_timeout(Duration::from_secs(2))
            .unwrap()
            .is_err()
    );
    assert!(read.join().unwrap().is_err());
    respond(&mut stream, old, ProtocolStatusCode::Ok, &[0, 1, 2, 3, 4]);
    let other = DiskSession::new(conn.clone(), 78, default_runtime_config_handle()).unwrap();
    let live = thread::spawn(move || other.read_at(0, &mut [0; 1]));
    let req = next(&mut stream, ReadAt);
    assert_eq!(req.session_id, 78);
    respond(&mut stream, req, ProtocolStatusCode::Ok, &[0, 1]);
    live.join().unwrap().unwrap();
    conn.close().unwrap();
}

#[test]
fn compressed_read_drains_before_pause_without_control_deadline() {
    let (session, mut stream) = setup();
    let reader = session.clone();
    let read = thread::spawn(move || {
        let mut buf = [0; 4096];
        reader.read_at(0, &mut buf).unwrap();
        assert_eq!(&buf[..], &b"ABCD".repeat(1024));
    });
    let old = next(&mut stream, ReadAt);
    let result = switch(&session);
    let pause = next(&mut stream, SessionPause);
    let mut body = vec![crate::protocol_client::IO_COMPRESS_ZSTD_3];
    body.extend(zstd::bulk::compress(&b"ABCD".repeat(1024), 3).unwrap());
    respond(&mut stream, old, ProtocolStatusCode::Ok, &body);
    read.join().unwrap();
    let started = std::time::Instant::now();
    let mut buf = vec![0; MAX_FRAME_PAYLOAD_BYTES];
    while started.elapsed() < Duration::from_millis(5200) {
        let heartbeat = parse_header(read_frame_into(&mut stream, &mut buf).unwrap()).unwrap();
        assert_eq!(heartbeat.op_code, ConnHeartbeat);
        respond(&mut stream, heartbeat, ProtocolStatusCode::Ok, &[]);
    }
    assert!(result.try_recv().is_err());
    respond(&mut stream, pause, ProtocolStatusCode::Ok, &[]);
    let change = next(&mut stream, CompactRenegotiate);
    respond(
        &mut stream,
        change,
        ProtocolStatusCode::Ok,
        &[0, 0, 1, 0, 0, 0],
    );
    let resume = next(&mut stream, SessionResume);
    respond(&mut stream, resume, ProtocolStatusCode::Ok, &[]);
    assert_eq!(result.recv_timeout(Duration::from_secs(2)).unwrap(), Ok(0));
    session.connection().close().unwrap();
}

#[test]
fn rejected_resume_never_reopens_io() {
    let (session, mut stream) = setup();
    let result = switch(&session);
    let pause = next(&mut stream, SessionPause);
    respond(&mut stream, pause, ProtocolStatusCode::Ok, &[]);
    let change = next(&mut stream, CompactRenegotiate);
    respond(
        &mut stream,
        change,
        ProtocolStatusCode::Ok,
        &[0, 0, 1, 0, 0, 0],
    );
    let resume = next(&mut stream, SessionResume);
    respond(
        &mut stream,
        resume,
        ProtocolStatusCode::ErrSessionUnavailable,
        &[],
    );
    assert_eq!(close_reason(&mut stream), SESSION_CLOSE_REASON_NORMAL_CLOSE);
    assert!(
        result
            .recv_timeout(Duration::from_secs(2))
            .unwrap()
            .is_err()
    );
    assert!(session.read_at(0, &mut [0; 1]).is_err());
    session.connection().close().unwrap();
}

#[test]
fn close_interrupts_unanswered_pause_and_waiting_io() {
    let (session, mut stream) = setup();
    let result = switch(&session);
    let _pause = next(&mut stream, SessionPause);
    let reader = session.clone();
    let read = thread::spawn(move || reader.read_at(0, &mut [0; 1]));
    session.close().unwrap();
    assert_eq!(close_reason(&mut stream), SESSION_CLOSE_REASON_NORMAL_CLOSE);
    assert!(
        result
            .recv_timeout(Duration::from_secs(2))
            .unwrap()
            .is_err()
    );
    assert!(read.join().unwrap().is_err());
    session.connection().close().unwrap();
}
