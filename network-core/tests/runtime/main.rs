#![cfg(feature = "test-support")]

use std::sync::Arc;
use std::sync::Condvar;
use std::sync::Mutex;
use std::sync::atomic::Ordering;
use std::thread;
use std::time::Duration;
use std::time::Instant;

use network_core::AuthCredentials;
use network_core::CodecError;
use network_core::EncodedPayload;
use network_core::LogicalSessionId;
use network_core::NetworkClientError;
use network_core::NetworkRuntimeEvent;
use network_core::PayloadCodec;
use network_core::ReconnectPolicy;
use network_core::SessionCloseReason;
use network_core::SessionLifecycleState;
use network_core::test_support::MockGateway;
use network_core::test_support::MockGatewayConfig;
use network_core::test_support::TestCodec;
use network_core::test_support::test_runtime;
use network_core::test_support::test_runtime_with_timings;

fn wait_until<F: FnMut() -> bool>(timeout: Duration, mut predicate: F) -> bool {
    let deadline = Instant::now() + timeout;
    loop {
        if predicate() {
            return true;
        }
        if Instant::now() >= deadline {
            return false;
        }
        thread::sleep(Duration::from_millis(5));
    }
}

fn fixed_request(
    gateway: &MockGateway,
    id: u64,
    codec: Arc<TestCodec>,
) -> network_core::NetworkSessionRequest {
    let mut request = gateway.open_request(LogicalSessionId::new(id), codec);
    request.reconnect = ReconnectPolicy::Disabled;
    request
}

fn collect_events() -> (
    Arc<Mutex<Vec<NetworkRuntimeEvent>>>,
    impl Fn(NetworkRuntimeEvent) + Send + Sync + 'static,
) {
    let events = Arc::new(Mutex::new(Vec::new()));
    let sink = Arc::clone(&events);
    (events, move |event| {
        sink.lock().unwrap_or_else(|e| e.into_inner()).push(event);
    })
}

fn event_count<F: Fn(&NetworkRuntimeEvent) -> bool>(
    events: &Arc<Mutex<Vec<NetworkRuntimeEvent>>>,
    predicate: F,
) -> usize {
    events
        .lock()
        .unwrap_or_else(|e| e.into_inner())
        .iter()
        .filter(|event| predicate(event))
        .count()
}

mod close;
mod control;
mod data;
mod diagnostics;
mod endpoint;
mod opening;
mod queues;
mod recovery;

struct BlockState {
    blocked: bool,
    released: bool,
    entered: bool,
}

struct BlockingDecodeCodec {
    versions: Vec<u16>,
    state: Arc<Mutex<BlockState>>,
    condvar: Arc<Condvar>,
}

impl BlockingDecodeCodec {
    fn new(versions: Vec<u16>) -> Self {
        Self {
            versions,
            state: Arc::new(Mutex::new(BlockState {
                blocked: false,
                released: false,
                entered: false,
            })),
            condvar: Arc::new(Condvar::new()),
        }
    }

    fn block(&self) {
        let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
        state.blocked = true;
        state.released = false;
        state.entered = false;
    }

    fn entered(&self) -> bool {
        self.state.lock().unwrap_or_else(|e| e.into_inner()).entered
    }

    fn release(&self) {
        let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
        state.released = true;
        self.condvar.notify_all();
    }
}

impl PayloadCodec for BlockingDecodeCodec {
    fn advertised_versions(&self) -> Vec<u16> {
        self.versions.clone()
    }

    fn encode(
        &self,
        _version: u16,
        input: &[u8],
        _bandwidth_gbps: Option<f64>,
    ) -> Result<EncodedPayload, CodecError> {
        Ok(EncodedPayload {
            compress: 0,
            payload: input.to_vec(),
        })
    }

    fn decode(
        &self,
        _version: u16,
        encoded: &EncodedPayload,
        expected_len: usize,
    ) -> Result<Vec<u8>, CodecError> {
        {
            let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
            if state.blocked && !state.released {
                state.entered = true;
                self.condvar.notify_all();
                while !state.released {
                    state = self.condvar.wait(state).unwrap_or_else(|e| e.into_inner());
                }
            }
        }
        match encoded.compress {
            0 if encoded.payload.len() == expected_len => Ok(encoded.payload.clone()),
            255 if encoded.payload.len() == 1 => Ok(vec![encoded.payload[0]; expected_len]),
            other => Err(CodecError::UnsupportedCompress {
                version: 0,
                compress: other,
            }),
        }
    }
}
