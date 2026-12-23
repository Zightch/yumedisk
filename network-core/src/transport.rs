use std::future::Future;
use std::io;
use std::net::TcpStream;
use std::pin::Pin;
use std::sync::Arc;
use std::sync::OnceLock;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::Ordering;
use std::task::Context;
use std::task::Poll;
use std::time::Duration;
use std::time::Instant;

use rustls::ClientConfig;
use rustls::RootCertStore;
use rustls::client::ClientConnection;
use rustls::pki_types::ServerName;
use tokio::io::AsyncRead;
use tokio::io::AsyncReadExt;
use tokio::io::AsyncWrite;
use tokio::io::AsyncWriteExt;
use tokio::net::TcpStream as TokioTcpStream;
use tokio_rustls::TlsConnector;

use crate::error::NetworkClientError;
use crate::types::ServerUrl;

pub const MAX_FRAME_PAYLOAD_BYTES: usize = 66_560;
pub(crate) const BOOTSTRAP_BUDGET: Duration = Duration::from_secs(5);

const HELLO_HEADER_SIZE: usize = 12;
const HELLO_VERSION: u8 = 2;
const HELLO_REQUEST: u8 = 1;
const HELLO_RESPONSE: u8 = 2;
const HELLO_MAGIC: [u8; 4] = *b"YDHL";

#[derive(Debug, Default)]
pub struct FrameDecoder {
    buffer: Vec<u8>,
}

impl FrameDecoder {
    pub fn new() -> Self {
        Self::default()
    }

    pub fn buffered_bytes(&self) -> usize {
        self.buffer.len()
    }

    pub fn push(&mut self, bytes: &[u8]) -> Result<Vec<Vec<u8>>, NetworkClientError> {
        self.buffer.extend_from_slice(bytes);
        let mut frames = Vec::new();
        let mut offset = 0usize;
        while self.buffer.len().saturating_sub(offset) >= 4 {
            let size_m1 = u32::from_be_bytes(
                self.buffer[offset..offset + 4]
                    .try_into()
                    .expect("frame length header"),
            ) as u64;
            let payload_len = size_m1 + 1;
            if payload_len > MAX_FRAME_PAYLOAD_BYTES as u64 {
                return Err(NetworkClientError::Protocol(
                    "frame payload size out of range".to_owned(),
                ));
            }
            let frame_end = offset + 4 + payload_len as usize;
            if frame_end > self.buffer.len() {
                break;
            }
            frames.push(self.buffer[offset + 4..frame_end].to_vec());
            offset = frame_end;
        }
        if offset > 0 {
            self.buffer.drain(..offset);
        }
        Ok(frames)
    }
}

pub fn encode_frame(payload: &[u8]) -> Result<Vec<u8>, NetworkClientError> {
    if payload.is_empty() || payload.len() > MAX_FRAME_PAYLOAD_BYTES {
        return Err(NetworkClientError::Protocol(
            "outbound frame payload size out of range".to_owned(),
        ));
    }
    let mut frame = Vec::with_capacity(4 + payload.len());
    frame.extend_from_slice(&((payload.len() - 1) as u32).to_be_bytes());
    frame.extend_from_slice(payload);
    Ok(frame)
}

pub(crate) fn build_hello_request() -> [u8; HELLO_HEADER_SIZE] {
    let mut header = [0u8; HELLO_HEADER_SIZE];
    header[0..4].copy_from_slice(&HELLO_MAGIC);
    header[4] = HELLO_VERSION;
    header[5] = HELLO_REQUEST;
    header[6..8].copy_from_slice(&0u16.to_be_bytes());
    header[8..12].copy_from_slice(&0u32.to_be_bytes());
    header
}

pub(crate) fn validate_hello_response(
    header: &[u8; HELLO_HEADER_SIZE],
) -> Result<(), NetworkClientError> {
    if header[0..4] != HELLO_MAGIC {
        return Err(NetworkClientError::Protocol(
            "hello magic invalid".to_owned(),
        ));
    }
    if header[4] != HELLO_VERSION {
        return Err(NetworkClientError::Protocol(
            "hello protocol version mismatch".to_owned(),
        ));
    }
    if header[5] != HELLO_RESPONSE {
        return Err(NetworkClientError::Protocol(
            "hello message type invalid".to_owned(),
        ));
    }
    let status = u16::from_be_bytes([header[6], header[7]]);
    let body_len = u32::from_be_bytes([header[8], header[9], header[10], header[11]]) as usize;
    if body_len != 0 {
        return Err(NetworkClientError::Protocol(
            "hello body must be empty".to_owned(),
        ));
    }
    match status {
        0 => Ok(()),
        1 => Err(NetworkClientError::Protocol(
            "hello protocol version rejected".to_owned(),
        )),
        2 => Err(NetworkClientError::Protocol(
            "hello bootstrap request rejected".to_owned(),
        )),
        _ => Err(NetworkClientError::Protocol(format!(
            "hello status {status} rejected"
        ))),
    }
}

pub(crate) struct BootstrappedTransport {
    pub(crate) tcp: TcpStream,
    pub(crate) tls: Option<ClientConnection>,
}

fn tls_client_config() -> Arc<ClientConfig> {
    static CONFIG: OnceLock<Arc<ClientConfig>> = OnceLock::new();
    let config = CONFIG.get_or_init(|| {
        let loaded = rustls_native_certs::load_native_certs();
        let mut roots = RootCertStore::empty();
        for certificate in loaded.certs {
            let _ = roots.add(certificate);
        }
        let config = ClientConfig::builder()
            .with_root_certificates(roots)
            .with_no_client_auth();
        Arc::new(config)
    });
    Arc::clone(config)
}

fn classify_resolve_error(error: io::Error) -> NetworkClientError {
    NetworkClientError::Transport(format!("resolve host failed: {error}"))
}

fn classify_tls_handshake_error(error: io::Error) -> NetworkClientError {
    // tokio-rustls surfaces rustls protocol/certificate/hostname failures as
    // InvalidData (or Other for client construction); socket failures keep the
    // underlying OS error kind and stay transport-retryable.
    match error.kind() {
        io::ErrorKind::InvalidData | io::ErrorKind::Other => {
            NetworkClientError::Crypto(format!("TLS handshake failed: {error}"))
        }
        _ => NetworkClientError::Transport(format!("TLS handshake I/O failed: {error}")),
    }
}

async fn resolve_host(
    url: &ServerUrl,
    deadline: tokio::time::Instant,
) -> Result<Vec<std::net::SocketAddr>, NetworkClientError> {
    let resolve = tokio::net::lookup_host((url.host_for_tls(), url.port()));
    match tokio::time::timeout_at(deadline, resolve).await {
        Ok(Ok(addresses)) => {
            let addresses: Vec<_> = addresses.collect();
            if addresses.is_empty() {
                Err(NetworkClientError::Transport(
                    "resolve host failed: no address".to_owned(),
                ))
            } else {
                Ok(addresses)
            }
        }
        Ok(Err(error)) => Err(classify_resolve_error(error)),
        Err(_) => Err(NetworkClientError::Transport(
            "DNS resolution timed out".to_owned(),
        )),
    }
}

async fn connect_tcp(
    addresses: Vec<std::net::SocketAddr>,
    deadline: tokio::time::Instant,
) -> Result<TokioTcpStream, NetworkClientError> {
    let mut last_error = None;
    for address in addresses {
        if tokio::time::Instant::now() >= deadline {
            return Err(NetworkClientError::Transport(
                "bootstrap budget exhausted during connect".to_owned(),
            ));
        }
        match tokio::time::timeout_at(deadline, TokioTcpStream::connect(address)).await {
            Ok(Ok(stream)) => {
                let _ = stream.set_nodelay(true);
                return Ok(stream);
            }
            Ok(Err(error)) => last_error = Some(format!("connect failed: {error}")),
            Err(_) => last_error = Some("connect timed out".to_owned()),
        }
    }
    Err(NetworkClientError::Transport(match last_error {
        Some(error) => error,
        None => "connect failed: no address".to_owned(),
    }))
}

async fn tls_handshake(
    url: &ServerUrl,
    tcp: TokioTcpStream,
    deadline: tokio::time::Instant,
) -> Result<tokio_rustls::client::TlsStream<TokioTcpStream>, NetworkClientError> {
    let config = tls_client_config();
    let server_name = ServerName::try_from(url.host_for_tls().to_owned())
        .map_err(|error| NetworkClientError::Crypto(format!("invalid TLS server name: {error}")))?;
    let connector = TlsConnector::from(config);
    match tokio::time::timeout_at(deadline, connector.connect(server_name, tcp)).await {
        Ok(Ok(stream)) => Ok(stream),
        Ok(Err(error)) => Err(classify_tls_handshake_error(error)),
        Err(_) => Err(NetworkClientError::Transport(
            "TLS handshake timed out".to_owned(),
        )),
    }
}

async fn exchange_hello<S>(
    stream: &mut S,
    deadline: tokio::time::Instant,
) -> Result<(), NetworkClientError>
where
    S: AsyncRead + AsyncWrite + Unpin,
{
    let request = build_hello_request();
    let write = async {
        stream.write_all(&request).await?;
        stream.flush().await
    };
    match tokio::time::timeout_at(deadline, write).await {
        Ok(Ok(())) => {}
        Ok(Err(error)) => {
            return Err(NetworkClientError::Transport(format!(
                "hello write failed: {error}"
            )));
        }
        Err(_) => {
            return Err(NetworkClientError::Transport(
                "hello write timed out".to_owned(),
            ));
        }
    }
    let mut response = [0u8; HELLO_HEADER_SIZE];
    match tokio::time::timeout_at(deadline, stream.read_exact(&mut response)).await {
        Ok(Ok(_)) => {}
        Ok(Err(error)) => {
            return Err(NetworkClientError::Transport(format!(
                "connection closed while reading hello response: {error}"
            )));
        }
        Err(_) => {
            return Err(NetworkClientError::Transport(
                "hello read timed out".to_owned(),
            ));
        }
    }
    validate_hello_response(&response)
}

async fn bootstrap_inner(
    url: &ServerUrl,
    deadline: tokio::time::Instant,
) -> Result<BootstrappedTransport, NetworkClientError> {
    let addresses = resolve_host(url, deadline).await?;
    let mut tcp = connect_tcp(addresses, deadline).await?;
    let (tcp, tls) = if url.is_tls() {
        let mut stream = tls_handshake(url, tcp, deadline).await?;
        exchange_hello(&mut stream, deadline).await?;
        let (tcp, connection) = stream.into_inner();
        (tcp, Some(connection))
    } else {
        exchange_hello(&mut tcp, deadline).await?;
        (tcp, None)
    };
    let tcp = tcp
        .into_std()
        .map_err(|error| NetworkClientError::Transport(format!("convert stream: {error}")))?;
    Ok(BootstrappedTransport { tcp, tls })
}

struct CancelOr<'a, F: Future> {
    inner: Pin<Box<F>>,
    cancel: &'a AtomicBool,
    sleep: Pin<Box<tokio::time::Sleep>>,
}

impl<F: Future> Future for CancelOr<'_, F> {
    type Output = Result<F::Output, NetworkClientError>;

    fn poll(mut self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<Self::Output> {
        if self.cancel.load(Ordering::Acquire) {
            return Poll::Ready(Err(NetworkClientError::Transport(
                "bootstrap cancelled".to_owned(),
            )));
        }
        if let Poll::Ready(output) = self.inner.as_mut().poll(cx) {
            return Poll::Ready(Ok(output));
        }
        if self.sleep.as_mut().poll(cx).is_pending() {
            return Poll::Pending;
        }
        self.sleep
            .as_mut()
            .reset(tokio::time::Instant::now() + Duration::from_millis(5));
        cx.waker().wake_by_ref();
        Poll::Pending
    }
}

#[cfg(feature = "probe")]
pub(crate) fn bootstrap(url: &ServerUrl) -> Result<BootstrappedTransport, NetworkClientError> {
    bootstrap_with_budget_cancelled(url, BOOTSTRAP_BUDGET, None)
}

pub(crate) fn bootstrap_with_budget_cancelled(
    url: &ServerUrl,
    budget: Duration,
    cancel: Option<&AtomicBool>,
) -> Result<BootstrappedTransport, NetworkClientError> {
    let deadline = Instant::now() + budget;
    if Instant::now() >= deadline {
        return Err(NetworkClientError::Transport(
            "bootstrap budget exhausted".to_owned(),
        ));
    }
    let runtime = tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
        .map_err(|error| NetworkClientError::Transport(format!("create runtime: {error}")))?;
    let tokio_deadline = tokio::time::Instant::from_std(deadline);
    let result = runtime.block_on(async {
        match cancel {
            Some(flag) => {
                let future = CancelOr {
                    inner: Box::pin(bootstrap_inner(url, tokio_deadline)),
                    cancel: flag,
                    sleep: Box::pin(tokio::time::sleep(Duration::from_millis(5))),
                };
                match tokio::time::timeout_at(tokio_deadline, future).await {
                    Ok(Ok(result)) => result,
                    Ok(Err(error)) => Err(error),
                    Err(_) => Err(NetworkClientError::Transport(
                        "bootstrap budget exhausted".to_owned(),
                    )),
                }
            }
            None => {
                match tokio::time::timeout_at(tokio_deadline, bootstrap_inner(url, tokio_deadline))
                    .await
                {
                    Ok(result) => result,
                    Err(_) => Err(NetworkClientError::Transport(
                        "bootstrap budget exhausted".to_owned(),
                    )),
                }
            }
        }
    });
    // Do not block close_all on a stuck blocking DNS resolver task.
    runtime.shutdown_background();
    result
}

#[cfg(test)]
mod tests;
