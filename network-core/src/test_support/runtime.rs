use crate::{
    CodecError, EncodedPayload, NetworkRuntime, PayloadCodec,
    connection::{ConnectionConfig, QueueLimits},
    runtime::RuntimeConfig,
};
use std::{
    sync::{
        Arc, Mutex,
        atomic::{AtomicBool, AtomicUsize},
    },
    time::Duration,
};

fn test_config() -> RuntimeConfig {
    RuntimeConfig {
        bootstrap_budget: Duration::from_secs(2),
        connection: ConnectionConfig {
            heartbeat_interval: Duration::from_millis(200),
            heartbeat_timeout: Duration::from_millis(600),
            ..Default::default()
        },
        control_timeout: Duration::from_secs(5),
        reconnect_backoff_initial: Duration::from_millis(20),
        reconnect_backoff_max: Duration::from_millis(100),
        fail_next_recovery_spawns: None,
    }
}

pub fn test_runtime() -> NetworkRuntime {
    NetworkRuntime::with_config(test_config())
}

pub fn test_runtime_with_control_timeout(control_timeout: Duration) -> NetworkRuntime {
    NetworkRuntime::with_config(RuntimeConfig {
        control_timeout,
        ..test_config()
    })
}

fn small_queues(heartbeat: usize, urgent: usize, normal: usize) -> RuntimeConfig {
    RuntimeConfig {
        connection: ConnectionConfig {
            heartbeat_interval: Duration::from_secs(30),
            heartbeat_timeout: Duration::from_secs(90),
            queue_limits: QueueLimits {
                heartbeat,
                urgent,
                normal,
            },
            ..Default::default()
        },
        reconnect_backoff_initial: Duration::from_millis(10),
        reconnect_backoff_max: Duration::from_millis(50),
        ..test_config()
    }
}

pub fn test_runtime_with_small_queues(
    heartbeat: usize,
    urgent: usize,
    normal: usize,
) -> NetworkRuntime {
    NetworkRuntime::with_config(small_queues(heartbeat, urgent, normal))
}

pub fn test_runtime_with_small_queues_and_pause(
    heartbeat: usize,
    urgent: usize,
    normal: usize,
) -> (NetworkRuntime, Arc<AtomicBool>) {
    let mut config = small_queues(heartbeat, urgent, normal);
    let pause = Arc::new(AtomicBool::new(false));
    config.connection.write_pause = Some(Arc::clone(&pause));
    (NetworkRuntime::with_config(config), pause)
}

pub fn active_runtime_thread_count() -> usize {
    crate::threads::active_count()
}

pub fn test_runtime_with_timings(
    heartbeat_interval: Duration,
    heartbeat_timeout: Duration,
    bootstrap_budget: Duration,
    reconnect_backoff: Duration,
) -> NetworkRuntime {
    NetworkRuntime::with_config(RuntimeConfig {
        bootstrap_budget,
        connection: ConnectionConfig {
            heartbeat_interval,
            heartbeat_timeout,
            ..Default::default()
        },
        reconnect_backoff_initial: reconnect_backoff,
        reconnect_backoff_max: reconnect_backoff,
        ..test_config()
    })
}

pub fn test_runtime_with_recovery_spawn_failures(count: usize) -> NetworkRuntime {
    NetworkRuntime::with_config(RuntimeConfig {
        fail_next_recovery_spawns: Some(Arc::new(AtomicUsize::new(count))),
        ..test_config()
    })
}

pub fn test_runtime_with_loss_callback_pause() -> (NetworkRuntime, Arc<AtomicBool>) {
    let mut config = test_config();
    let pause = Arc::new(AtomicBool::new(false));
    config.connection.before_loss_callback_pause = Some(Arc::clone(&pause));
    (NetworkRuntime::with_config(config), pause)
}

#[derive(Clone)]
pub struct TestCodec {
    versions: Arc<Mutex<Vec<u16>>>,
}

impl TestCodec {
    pub fn new(versions: Vec<u16>) -> Self {
        Self {
            versions: Arc::new(Mutex::new(versions)),
        }
    }

    pub fn set_versions(&self, versions: Vec<u16>) {
        *self.versions.lock().unwrap_or_else(|e| e.into_inner()) = versions;
    }
}

impl PayloadCodec for TestCodec {
    fn advertised_versions(&self) -> Vec<u16> {
        self.versions
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .clone()
    }

    fn encode(
        &self,
        _version: u16,
        input: &[u8],
        _bandwidth_gbps: Option<f64>,
    ) -> Result<EncodedPayload, CodecError> {
        if input.is_empty() || input.len() > crate::MAX_DATA_PLANE_RAW_BYTES {
            return Err(CodecError::InvalidInput(
                "input length out of range".to_owned(),
            ));
        }
        let first = input[0];
        if input.iter().all(|byte| *byte == first) {
            Ok(EncodedPayload {
                compress: 255,
                payload: vec![first],
            })
        } else {
            Ok(EncodedPayload {
                compress: 0,
                payload: input.to_vec(),
            })
        }
    }

    fn decode(
        &self,
        _version: u16,
        encoded: &EncodedPayload,
        expected_len: usize,
    ) -> Result<Vec<u8>, CodecError> {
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
