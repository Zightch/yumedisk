//! Client runtime for the YumeDisk network disk protocol.
//!
//! The default public surface is intentionally small: [`NetworkRuntime`],
//! [`DiskSession`], [`EndpointLease`], the injected [`PayloadCodec`] port,
//! runtime events, status, errors and read-only diagnostic snapshots.
//! Protocol frames, physical connections and recovery internals stay private.

mod byteio;
mod codec;
mod connection;
mod diagnostics;
mod endpoint;
mod error;
mod protocol;
mod runtime;
mod session;
mod threads;
mod transport;
mod types;
mod work_pool;

pub use codec::{CodecError, EncodedPayload, PayloadCodec};
pub use diagnostics::{
    ConnectionDiagnosticSnapshot, DiskSessionDiagnosticSnapshot, NetworkDisconnectDiagnostic,
    NetworkDisconnectReason, TransportDiagnosticSnapshot,
};
pub use error::NetworkClientError;
pub use runtime::{
    EndpointLease, NetworkRuntime, NetworkRuntimeEvent, NetworkSessionRequest, SessionStatus,
};
pub use session::DiskSession;
pub use types::{
    AuthCredentials, LogicalSessionId, MAX_DATA_PLANE_RAW_BYTES, ReconnectPolicy, ServerScheme,
    ServerUrl, ServerUrlParseError, SessionCloseReason, SessionLifecycleState, SessionMetadata,
};

#[cfg(feature = "probe")]
pub mod probe;

#[cfg(feature = "test-support")]
pub mod test_support;

pub use types::MAX_DATA_PLANE_RAW_BYTES as MAX_RAW_SESSION_FRAME_BYTES;
