use cache::{CacheError, CacheFault};
use network_core::DiskSession;
use network_core::NetworkClientError;
use yddr::EventPriority;
use yddr::ProductSpan;
use yddr::RuntimePoint;
use yddr::diagnostic_hub;
use yddr::product_recorder;
use yddr::runtime_boundary;

pub mod application_action {
    pub const STARTUP: u16 = 1;
    pub const SHUTDOWN: u16 = 2;
    pub const RESTORE_STATE: u16 = 3;
    pub const OPEN_BACKEND_SESSION: u16 = 4;
    pub const RESCAN_DISKS: u16 = 5;
    pub const MOUNT_DISK: u16 = 6;
    pub const EJECT_DISK: u16 = 7;
}

pub mod connection_action {
    pub const DISCONNECTED: u16 = 1;
    pub const ACQUIRE: u16 = 2;
    pub const AUTHENTICATE: u16 = 3;
}

pub mod diagnostics_session_action {
    pub const START: u16 = 1;
    pub const STOP: u16 = 2;
}

pub mod session_action {
    pub const REMOTE_CLOSE: u16 = 3;
    pub const APPKERNEL_BROKEN: u16 = 4;
    pub const OPEN: u16 = 5;
    pub const DESCRIBE: u16 = 6;
    pub const CLOSE: u16 = 7;
}

pub mod io_action {
    pub const READ: u16 = 1;
    pub const WRITE: u16 = 2;
    pub const CACHE_READ: u16 = 3;
    pub const CACHE_WRITE: u16 = 4;
}

pub fn is_enabled() -> bool {
    diagnostic_hub().active_generation().is_some()
}

pub fn start_operation(
    priority: EventPriority,
    point: RuntimePoint,
    product_session_id: Option<u64>,
) -> Option<ProductSpan> {
    if !is_enabled() {
        return None;
    }

    let recorder = product_recorder();
    let context = recorder.new_operation_context();
    let operation_id = context.operation_id();
    let mut context = context.with_request_id(operation_id);
    if let Some(session_id) = product_session_id {
        context = context.with_product_session_id(session_id);
    }
    Some(recorder.start_span(priority, context, point))
}

pub fn finish_operation(span: Option<ProductSpan>, result_code: i64) {
    if let Some(span) = span {
        let _ = span.finish(result_code);
    }
}

pub fn start_network_io(
    session: &DiskSession,
    write: bool,
    offset: u64,
    length: usize,
) -> Option<ProductSpan> {
    start_io(session, write, false, offset, length)
}

pub fn start_cache_io(
    session: &DiskSession,
    write: bool,
    offset: u64,
    length: usize,
) -> Option<ProductSpan> {
    start_io(session, write, true, offset, length)
}

pub fn finish_network_operation<T>(
    span: Option<ProductSpan>,
    result: &Result<T, NetworkClientError>,
) {
    finish_operation(
        span,
        result
            .as_ref()
            .err()
            .map(network_error_code)
            .map(i64::from)
            .unwrap_or(0),
    );
}

pub fn finish_cache_operation<T>(span: Option<ProductSpan>, result: &Result<T, CacheError>) {
    finish_operation(
        span,
        result
            .as_ref()
            .err()
            .map(cache_error_code)
            .map(i64::from)
            .unwrap_or(0),
    );
}

pub fn record_application_action(action: u16) {
    record_critical_action(RuntimePoint::new(
        runtime_boundary::APPLICATION_REQUEST,
        action,
    ));
}

pub fn record_diagnostics_session_action(action: u16) {
    record_critical_action(RuntimePoint::new(
        runtime_boundary::SESSION_LIFECYCLE,
        action,
    ));
}

fn start_io(
    session: &DiskSession,
    write: bool,
    cached: bool,
    offset: u64,
    length: usize,
) -> Option<ProductSpan> {
    let action = match (cached, write) {
        (false, false) => io_action::READ,
        (false, true) => io_action::WRITE,
        (true, false) => io_action::CACHE_READ,
        (true, true) => io_action::CACHE_WRITE,
    };
    start_operation(
        EventPriority::Normal,
        RuntimePoint::new(runtime_boundary::IO, action).with_range(offset, saturating_u64(length)),
        Some(session.session_id()),
    )
}

fn record_critical_action(point: RuntimePoint) {
    if !is_enabled() {
        return;
    }
    let recorder = product_recorder();
    let context = recorder.new_operation_context();
    let _ = recorder.instant_with_stack(EventPriority::Critical, context, point, 0);
}

pub(crate) fn network_error_code(error: &NetworkClientError) -> u32 {
    match error {
        NetworkClientError::InvalidArgument(_) => 1,
        NetworkClientError::InvalidState(_) => 2,
        NetworkClientError::UnauthorizedDisk { .. } => 3,
        NetworkClientError::OpenRejected => 4,
        NetworkClientError::InvalidIo(_) => 5,
        NetworkClientError::IoFailed => 6,
        NetworkClientError::SessionUnavailable => 7,
        NetworkClientError::Protocol(_) => 11,
        NetworkClientError::Transport(_) => 12,
        NetworkClientError::Crypto(_) => 13,
        NetworkClientError::CompressionVersionMismatch => 15,
    }
}

pub(crate) fn cache_error_code(error: &CacheError) -> u32 {
    match error {
        CacheError::InvalidConfig(_) => 1,
        CacheError::InvalidRange { .. } => 2,
        CacheError::Internal(CacheFault::BufferTooSmall { .. }) => 3,
        CacheError::Internal(CacheFault::ArithmeticOverflow(_)) => 4,
        CacheError::Internal(CacheFault::InvalidBlockDataLength { .. }) => 5,
        CacheError::Internal(CacheFault::InvalidValidLength { .. }) => 6,
        CacheError::BackendIo { .. } => 9,
        CacheError::TimedOut { .. } => 10,
        CacheError::Internal(CacheFault::ResidentBlockAlreadyExists { .. }) => 11,
        CacheError::Internal(CacheFault::InvariantViolation(_)) => 12,
        CacheError::Stopped => 13,
        // 14 原为 NotImplemented，保留编号不复用。
        CacheError::Internal(CacheFault::WorkerStart(_)) => 15,
    }
}

fn saturating_u64(value: usize) -> u64 {
    u64::try_from(value).unwrap_or(u64::MAX)
}

#[cfg(test)]
mod tests {
    use super::is_enabled;
    use super::network_error_code;
    use super::start_operation;
    use network_core::NetworkClientError;
    use yddr::EventPriority;
    use yddr::RuntimePoint;
    use yddr::runtime_boundary;

    #[test]
    fn cache_error_codes_remain_stable_after_grouping_faults() {
        use super::{cache_error_code, CacheError, CacheFault};
        let cases = [
            (CacheError::Internal(CacheFault::ArithmeticOverflow("offset")), 4),
            (CacheError::BackendIo {
                operation: "read_at",
                source: cache::AtIoError::Unavailable("offline".into()),
            }, 9),
            (CacheError::Internal(CacheFault::ResidentBlockAlreadyExists { block_index: 0 }), 11),
            (CacheError::Internal(CacheFault::InvariantViolation("state")), 12),
            (CacheError::Stopped, 13),
            (CacheError::Internal(CacheFault::WorkerStart("thread".into())), 15),
        ];
        for (error, code) in cases {
            assert_eq!(cache_error_code(&error), code);
        }
    }

    #[test]
    fn stopped_recorder_skips_operation_context_and_span() {
        assert!(!is_enabled());
        assert!(
            start_operation(
                EventPriority::Normal,
                RuntimePoint::new(runtime_boundary::IO, 1),
                None,
            )
            .is_none()
        );
    }

    #[test]
    fn network_error_codes_keep_stable_product_categories() {
        let cases = [
            (NetworkClientError::InvalidArgument("bad argument"), 1),
            (NetworkClientError::InvalidState("bad state"), 2),
            (
                NetworkClientError::UnauthorizedDisk {
                    disk_id: "disk-0".to_owned(),
                },
                3,
            ),
            (NetworkClientError::OpenRejected, 4),
            (NetworkClientError::InvalidIo("bad io"), 5),
            (NetworkClientError::IoFailed, 6),
            (NetworkClientError::SessionUnavailable, 7),
            (NetworkClientError::Protocol("protocol".to_owned()), 11),
            (NetworkClientError::Transport("transport".to_owned()), 12),
            (NetworkClientError::Crypto("crypto".to_owned()), 13),
            (NetworkClientError::CompressionVersionMismatch, 15),
        ];

        for (error, expected) in cases {
            assert_eq!(
                network_error_code(&error),
                expected,
                "unexpected product code for {error:?}"
            );
            assert_eq!(
                network_error_code(&error),
                u32::from(error.diagnostic_kind()),
                "product code must match diagnostic category for {error:?}"
            );
        }
    }
}
