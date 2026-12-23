mod connection;
mod wire;

use connection::connection_loop;
pub(super) use wire::write_payload;

use super::{ConnHandle, MockShared};
use std::{
    collections::HashSet,
    net::TcpListener,
    sync::{Arc, Mutex, atomic::Ordering},
    thread::{self, JoinHandle},
    time::Duration,
};

pub(super) fn accept_loop(
    listener: TcpListener,
    shared: Arc<MockShared>,
    handles: Arc<Mutex<Vec<JoinHandle<()>>>>,
) {
    while !shared.stop.load(Ordering::Acquire) {
        match listener.accept() {
            Ok((stream, _)) => {
                if shared.stop.load(Ordering::Acquire) {
                    break;
                }
                let _ = stream.set_nodelay(true);
                let writer = match stream.try_clone() {
                    Ok(writer) => Arc::new(Mutex::new(writer)),
                    Err(_) => continue,
                };
                let wire_sessions = Arc::new(Mutex::new(HashSet::new()));
                shared
                    .connections
                    .lock()
                    .unwrap_or_else(|e| e.into_inner())
                    .push(ConnHandle {
                        writer: Arc::clone(&writer),
                        wire_sessions: Arc::clone(&wire_sessions),
                    });
                let connection_shared = Arc::clone(&shared);
                if let Ok(handle) = thread::Builder::new()
                    .name("mock-gateway-conn".to_owned())
                    .spawn(move || {
                        connection_loop(stream, writer, wire_sessions, connection_shared)
                    })
                {
                    handles
                        .lock()
                        .unwrap_or_else(|e| e.into_inner())
                        .push(handle);
                }
            }
            Err(_) => {
                if shared.stop.load(Ordering::Acquire) {
                    break;
                }
                thread::sleep(Duration::from_millis(5));
            }
        }
    }
}
