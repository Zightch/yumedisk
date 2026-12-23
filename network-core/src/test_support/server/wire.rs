use super::MockShared;
use std::{
    io::{Read, Write},
    net::TcpStream,
    sync::{
        Arc, Mutex,
        atomic::{AtomicBool, Ordering},
    },
    thread,
    time::Duration,
};

pub(super) fn write_all_locked(
    writer: &Arc<Mutex<TcpStream>>,
    bytes: &[u8],
) -> std::io::Result<()> {
    let guard = writer.lock().unwrap_or_else(|e| e.into_inner());
    let mut stream = &*guard;
    stream.write_all(bytes)
}

pub(in crate::test_support) fn write_payload(
    writer: &Arc<Mutex<TcpStream>>,
    payload: &[u8],
) -> std::io::Result<()> {
    let frame = crate::transport::encode_frame(payload).map_err(|error| {
        std::io::Error::new(std::io::ErrorKind::InvalidInput, error.to_string())
    })?;
    write_all_locked(writer, &frame)
}

fn write_hello_response(writer: &Arc<Mutex<TcpStream>>) -> std::io::Result<()> {
    let mut response = [0u8; 12];
    response[0..4].copy_from_slice(b"YDHL");
    response[4] = 2;
    response[5] = 2;
    write_all_locked(writer, &response)
}

pub(super) fn perform_handshake(
    stream: &mut TcpStream,
    writer: &Arc<Mutex<TcpStream>>,
    shared: &MockShared,
) -> bool {
    let _ = stream.set_read_timeout(Some(Duration::from_millis(50)));
    let no_pause = AtomicBool::new(false);
    let mut hello = [0u8; 12];
    if !read_exact_until(stream, &mut hello, &shared.stop, &no_pause) {
        return false;
    }
    if hello[0..4] != *b"YDHL" || hello[4] != 2 || hello[5] != 1 || hello[6..12] != [0; 6] {
        return false;
    }
    while shared.hold_hello_response.load(Ordering::Acquire) && !shared.stop.load(Ordering::Acquire)
    {
        thread::sleep(Duration::from_millis(5));
    }
    if shared.bad_hello_response.load(Ordering::Acquire) {
        let mut response = [0u8; 12];
        response[0..4].copy_from_slice(b"BAD!");
        let _ = write_all_locked(writer, &response);
        return false;
    }
    write_hello_response(writer).is_ok()
}

fn read_exact_until(
    stream: &mut TcpStream,
    bytes: &mut [u8],
    stop: &AtomicBool,
    pause: &AtomicBool,
) -> bool {
    let mut offset = 0usize;
    while offset < bytes.len() {
        if stop.load(Ordering::Acquire) {
            return false;
        }
        if pause.load(Ordering::Acquire) {
            thread::sleep(Duration::from_millis(5));
            continue;
        }
        match stream.read(&mut bytes[offset..]) {
            Ok(0) => return false,
            Ok(read) => offset += read,
            Err(error)
                if matches!(
                    error.kind(),
                    std::io::ErrorKind::WouldBlock | std::io::ErrorKind::TimedOut
                ) =>
            {
                continue;
            }
            Err(error) if error.kind() == std::io::ErrorKind::Interrupted => continue,
            Err(_) => return false,
        }
    }
    true
}

pub(super) fn read_frame(
    stream: &mut TcpStream,
    stop: &AtomicBool,
    pause: &AtomicBool,
) -> Option<Vec<u8>> {
    let mut header = [0u8; 4];
    if !read_exact_until(stream, &mut header, stop, pause) {
        return None;
    }
    let payload_len = u64::from(u32::from_be_bytes(header)) + 1;
    if payload_len == 0 || payload_len > crate::transport::MAX_FRAME_PAYLOAD_BYTES as u64 {
        return None;
    }
    let mut payload = vec![0u8; payload_len as usize];
    if !read_exact_until(stream, &mut payload, stop, pause) {
        return None;
    }
    Some(payload)
}

pub(super) fn parse_versions(body: &[u8]) -> Result<Vec<u16>, ()> {
    if body.is_empty() {
        return Err(());
    }
    let count = body[0] as usize;
    if count == 0 || count > 64 || body.len() != 1 + count * 2 {
        return Err(());
    }
    let mut versions = Vec::with_capacity(count);
    for index in 0..count {
        let start = 1 + index * 2;
        versions.push(u16::from_be_bytes([body[start], body[start + 1]]));
    }
    Ok(versions)
}

pub(super) fn decode_raw_or_solid(
    compress: u8,
    payload: &[u8],
    expected: usize,
) -> Option<Vec<u8>> {
    if expected == 0 || expected > crate::MAX_DATA_PLANE_RAW_BYTES {
        return None;
    }
    match compress {
        0 if payload.len() == expected => Some(payload.to_vec()),
        255 if payload.len() == 1 => Some(vec![payload[0]; expected]),
        _ => None,
    }
}

pub(super) fn read_response_body(shared: &MockShared, offset: u64, length: usize) -> Vec<u8> {
    let data = shared.data.lock().unwrap_or_else(|e| e.into_inner());
    let mut body = Vec::with_capacity(1 + length);
    body.push(0);
    let start = usize::try_from(offset).unwrap_or(usize::MAX);
    if start
        .checked_add(length)
        .is_some_and(|end| end <= data.len())
    {
        body.extend_from_slice(&data[start..start + length]);
    } else {
        body.extend(std::iter::repeat_n(0u8, length));
    }
    body
}
