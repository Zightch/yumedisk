use std::env;
use std::fs::File;
use std::fs::OpenOptions;
use std::io::Write;
use std::path::Path;
use std::sync::Mutex;
use std::sync::OnceLock;
use std::time::SystemTime;
use std::time::UNIX_EPOCH;

use super::protocol_client::parse_header;

const TRACE_PATH_ENV: &str = "YUMEDISK_TRACE_PATH";
const TRACE_PROCESS_ENV: &str = "YUMEDISK_TRACE_PROCESS";

struct TraceState {
    process: String,
    file: Mutex<File>,
}

pub struct Event<'a> {
    pub source: &'a str,
    pub event: &'a str,
    pub conn_id: u64,
    pub queue: &'a str,
    pub direction: &'a str,
    pub payload_bytes: usize,
    pub op_code: u8,
    pub flags: u8,
    pub status_code: u16,
    pub request_id: u64,
    pub session_id: u64,
    pub route_connection_id: u64,
    pub upstream_session_id: u64,
    pub gateway_session_id: u64,
    pub note: &'a str,
}

static TRACE_STATE: OnceLock<Option<TraceState>> = OnceLock::new();

#[allow(dead_code)]
pub fn enabled() -> bool {
    state().is_some()
}

pub fn record(event: Event<'_>) {
    let Some(state) = state() else {
        return;
    };

    let ts_unix_ns = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .expect("system clock should be after unix epoch")
        .as_nanos();
    let line = format!(
        concat!(
            "{{",
            "\"ts_unix_ns\":{},",
            "\"process\":\"{}\",",
            "\"source\":\"{}\",",
            "\"event\":\"{}\",",
            "\"conn_id\":{},",
            "\"queue\":\"{}\",",
            "\"direction\":\"{}\",",
            "\"payload_bytes\":{},",
            "\"op_code\":{},",
            "\"flags\":{},",
            "\"status_code\":{},",
            "\"request_id\":{},",
            "\"session_id\":{},",
            "\"route_connection_id\":{},",
            "\"upstream_session_id\":{},",
            "\"gateway_session_id\":{},",
            "\"note\":\"{}\"",
            "}}\n"
        ),
        ts_unix_ns,
        escape_json(&state.process),
        escape_json(event.source),
        escape_json(event.event),
        event.conn_id,
        escape_json(event.queue),
        escape_json(event.direction),
        event.payload_bytes,
        event.op_code,
        event.flags,
        event.status_code,
        event.request_id,
        event.session_id,
        event.route_connection_id,
        event.upstream_session_id,
        event.gateway_session_id,
        escape_json(event.note),
    );

    let mut file = state.file.lock().expect("trace file mutex poisoned");
    let _ = file.write_all(line.as_bytes());
}

pub fn observe_payload(
    source: &str,
    event_name: &str,
    conn_id: u64,
    queue: &str,
    direction: &str,
    payload: &[u8],
) {
    match parse_header(payload) {
        Ok(header) => record(Event {
            source,
            event: event_name,
            conn_id,
            queue,
            direction,
            payload_bytes: payload.len(),
            op_code: header.op_code as u8,
            flags: header.flags,
            status_code: header.status_code.code(),
            request_id: header.request_id,
            session_id: header.session_id,
            route_connection_id: 0,
            upstream_session_id: 0,
            gateway_session_id: 0,
            note: "",
        }),
        Err(_) => record(Event {
            source,
            event: event_name,
            conn_id,
            queue,
            direction,
            payload_bytes: payload.len(),
            op_code: 0,
            flags: 0,
            status_code: 0,
            request_id: 0,
            session_id: 0,
            route_connection_id: 0,
            upstream_session_id: 0,
            gateway_session_id: 0,
            note: "parse_header_failed",
        }),
    }
}

fn state() -> Option<&'static TraceState> {
    TRACE_STATE.get_or_init(init_state).as_ref()
}

fn init_state() -> Option<TraceState> {
    let path = env::var(TRACE_PATH_ENV).ok()?;
    let path = path.trim();
    if path.is_empty() {
        return None;
    }

    let parent = Path::new(path).parent()?;
    if std::fs::create_dir_all(parent).is_err() {
        return None;
    }

    let file = OpenOptions::new()
        .create(true)
        .append(true)
        .open(path)
        .ok()?;
    let process = env::var(TRACE_PROCESS_ENV)
        .ok()
        .map(|value| value.trim().to_string())
        .filter(|value| !value.is_empty())
        .unwrap_or_else(|| "client".to_string());

    Some(TraceState {
        process,
        file: Mutex::new(file),
    })
}

fn escape_json(input: &str) -> String {
    let mut output = String::with_capacity(input.len());
    for ch in input.chars() {
        match ch {
            '\\' => output.push_str("\\\\"),
            '"' => output.push_str("\\\""),
            '\n' => output.push_str("\\n"),
            '\r' => output.push_str("\\r"),
            '\t' => output.push_str("\\t"),
            _ => output.push(ch),
        }
    }
    output
}
