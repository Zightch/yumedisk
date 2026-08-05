use backend_rust::BackendDiagnosticHandle;
use backend_rust::BackendDiagnosticSnapshot;
use cache::CacheDiagnosticHandle;
use cache::CacheDiagnosticSnapshot;
use cache::CacheError;
use network_core::client::DiskSession;
use network_core::client::DiskSessionDiagnosticSnapshot;
use network_core::client::GatewayConnectionDiagnosticSnapshot;
use network_core::client::NetworkClientError;
use network_core::client::NetworkDisconnectDiagnostic;
use network_core::client::TransportDiagnosticSnapshot;
use yddr::DiagnosticContext;
use yddr::EventPriority;
use yddr::IncidentEvent;
use yddr::IncidentSeverity;
use yddr::ProductSnapshot;
use yddr::RuntimePoint;
use yddr::SnapshotCapture;
use yddr::SnapshotEntry;
use yddr::SnapshotProviderRegistration;
use yddr::diagnostic_hub;
use yddr::incident_flag;
use yddr::incident_kind;
use yddr::product_recorder;
use yddr::runtime_boundary;
use yddr::snapshot_flag;
use yddr::snapshot_kind;
use yddr::snapshot_source;

const SNAPSHOT_UNAVAILABLE: i64 = 1;
const SNAPSHOT_ENCODING_FAILED: i64 = 2;

const IO_ACTION_READ: u16 = 1;
const IO_ACTION_WRITE: u16 = 2;
const IO_ACTION_CACHE_READ: u16 = 3;
const IO_ACTION_CACHE_WRITE: u16 = 4;
const CONNECTION_ACTION_DISCONNECTED: u16 = 1;
const SESSION_ACTION_REMOTE_CLOSE: u16 = 3;
const SESSION_ACTION_APPKERNEL_BROKEN: u16 = 4;
const DROP_ACTION_TERMINAL_MEDIA: u16 = 1;

#[derive(Default)]
pub(crate) struct SnapshotRegistrations {
    registrations: Vec<SnapshotProviderRegistration>,
}

impl SnapshotRegistrations {
    fn register<F>(&mut self, source_id: u32, kind: u32, callback: F)
    where
        F: Fn(yddr::SnapshotRequestContext) -> SnapshotCapture + Send + Sync + 'static,
    {
        if let Ok(registration) =
            diagnostic_hub().register_snapshot_provider(source_id, kind, callback)
        {
            self.registrations.push(registration);
        }
    }

    fn append(&mut self, mut other: Self) {
        self.registrations.append(&mut other.registrations);
    }
}

#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub(crate) struct NetworkMountDiagnosticSnapshot {
    pub connection_count: u32,
    pub connected_connection_count: u32,
    pub mounted_disk_count: u32,
    pub cached_disk_count: u32,
    pub terminal_session_count: u32,
    pub pending_cleanup_count: u32,
    pub pending_data_changed_count: u32,
}

pub(crate) fn register_host_snapshot_providers<F>(
    backend: BackendDiagnosticHandle,
    mounts: F,
) -> SnapshotRegistrations
where
    F: Fn() -> Option<NetworkMountDiagnosticSnapshot> + Send + Sync + 'static,
{
    let mut registrations = SnapshotRegistrations::default();
    registrations.register(
        snapshot_source::BACKEND,
        snapshot_kind::BACKEND,
        move |_| capture_backend(&backend),
    );
    registrations.register(
        snapshot_source::NETWORK_MOUNTS,
        snapshot_kind::NETWORK_MOUNTS,
        move |_| match mounts() {
            Some(snapshot) => capture_mounts(snapshot),
            None => SnapshotCapture::unavailable(SNAPSHOT_UNAVAILABLE),
        },
    );
    registrations
}

pub(crate) fn register_network_media_snapshot_providers(
    session: DiskSession,
    cache: Option<CacheDiagnosticHandle>,
) -> SnapshotRegistrations {
    let mut registrations = SnapshotRegistrations::default();
    registrations.register(
        snapshot_source::NETWORK_CORE,
        snapshot_kind::NETWORK_DISK_SESSION,
        move |_| capture_disk_session(&session),
    );
    if let Some(cache) = cache {
        let mut cache_registrations = SnapshotRegistrations::default();
        cache_registrations.register(snapshot_source::CACHE, snapshot_kind::CACHE, move |_| {
            capture_cache(&cache)
        });
        registrations.append(cache_registrations);
    }
    registrations
}

pub(crate) fn record_network_disconnect(diagnostic: NetworkDisconnectDiagnostic) {
    let recorder = product_recorder();
    let context = recorder.new_operation_context();
    let _ = recorder.instant(
        EventPriority::Critical,
        context,
        RuntimePoint::new(
            runtime_boundary::CONNECTION_LIFECYCLE,
            CONNECTION_ACTION_DISCONNECTED,
        )
        .with_value(i64::from(diagnostic.reason_kind)),
    );
    let incident = recorder.incident(
        context,
        IncidentEvent::new(
            incident_kind::TRANSPORT_FAILURE,
            IncidentSeverity::ERROR,
            u64::from(diagnostic.reason_kind),
        )
        .with_flags(incident_flag::SOURCE_TRANSPORT),
        i64::from(diagnostic.reason_kind),
    );
    record_inline_snapshot(
        incident.context(),
        connection_product_snapshot(
            snapshot_kind::NETWORK_CONNECTION,
            &diagnostic.connection,
            snapshot_flag::INCIDENT_START,
        ),
    );
}

pub(crate) fn record_network_io_failure(
    session: &DiskSession,
    error: &NetworkClientError,
    write: bool,
    offset: u64,
    length: usize,
) {
    let error_code = network_error_code(error);
    let recorder = product_recorder();
    let context = recorder.new_operation_context();
    let _ = recorder.instant(
        EventPriority::Critical,
        context,
        RuntimePoint::new(
            runtime_boundary::IO,
            if write {
                IO_ACTION_WRITE
            } else {
                IO_ACTION_READ
            },
        )
        .with_range(offset, saturating_u64(length))
        .with_value(i64::from(error_code)),
    );
    let (kind, source) = match error {
        NetworkClientError::SessionUnavailable => (
            incident_kind::SESSION_UNAVAILABLE,
            incident_flag::SOURCE_SESSION,
        ),
        NetworkClientError::Transport(_)
        | NetworkClientError::Protocol(_)
        | NetworkClientError::Crypto(_) => (
            incident_kind::TRANSPORT_FAILURE,
            incident_flag::SOURCE_TRANSPORT,
        ),
        _ => (incident_kind::SYSTEM_ERROR, incident_flag::SOURCE_PRODUCT),
    };
    let incident = recorder.incident(
        context,
        IncidentEvent::new(kind, IncidentSeverity::ERROR, u64::from(error_code)).with_flags(source),
        i64::from(error_code),
    );
    record_inline_snapshot(
        incident.context(),
        disk_session_product_snapshot(session, snapshot_flag::INCIDENT_START),
    );
}

pub(crate) fn record_cache_failure(
    cache: CacheDiagnosticHandle,
    error: &CacheError,
    write: bool,
    offset: u64,
    length: usize,
) {
    let error_code = cache_error_code(error);
    let recorder = product_recorder();
    let context = recorder.new_operation_context();
    let _ = recorder.instant(
        EventPriority::Critical,
        context,
        RuntimePoint::new(
            runtime_boundary::IO,
            if write {
                IO_ACTION_CACHE_WRITE
            } else {
                IO_ACTION_CACHE_READ
            },
        )
        .with_range(offset, saturating_u64(length))
        .with_value(i64::from(error_code)),
    );
    let incident = recorder.incident(
        context,
        IncidentEvent::new(
            incident_kind::CACHE_FAILURE,
            IncidentSeverity::ERROR,
            u64::from(error_code),
        )
        .with_flags(incident_flag::SOURCE_CACHE),
        i64::from(error_code),
    );
    record_inline_snapshot(
        incident.context(),
        cache_product_snapshot(cache.try_snapshot(), snapshot_flag::INCIDENT_START),
    );
}

pub(crate) fn record_terminal_drop_decision(error: &NetworkClientError) {
    let code = network_error_code(error);
    let recorder = product_recorder();
    let context = recorder.new_operation_context();
    let _ = recorder.instant(
        EventPriority::Critical,
        context,
        RuntimePoint::new(runtime_boundary::DROP_DECISION, DROP_ACTION_TERMINAL_MEDIA)
            .with_value(i64::from(code)),
    );
    let _ = recorder.incident(
        context,
        IncidentEvent::new(
            incident_kind::DROP_DECISION,
            IncidentSeverity::ERROR,
            u64::from(code),
        )
        .with_flags(incident_flag::SOURCE_DROP),
        i64::from(code),
    );
}

pub(crate) fn record_remote_session_close(reason_code: u16) {
    let recorder = product_recorder();
    let context = recorder.new_operation_context();
    let _ = recorder.instant(
        EventPriority::Critical,
        context,
        RuntimePoint::new(
            runtime_boundary::SESSION_LIFECYCLE,
            SESSION_ACTION_REMOTE_CLOSE,
        )
        .with_value(i64::from(reason_code)),
    );
    let _ = recorder.incident(
        context,
        IncidentEvent::new(
            incident_kind::SESSION_UNAVAILABLE,
            IncidentSeverity::ERROR,
            u64::from(reason_code),
        )
        .with_flags(incident_flag::SOURCE_SESSION),
        i64::from(reason_code),
    );
}

pub(crate) fn record_appkernel_session_broken(status: i32) {
    let code = u64::from(status.unsigned_abs());
    let recorder = product_recorder();
    let context = recorder.new_operation_context();
    let _ = recorder.instant(
        EventPriority::Critical,
        context,
        RuntimePoint::new(
            runtime_boundary::SESSION_LIFECYCLE,
            SESSION_ACTION_APPKERNEL_BROKEN,
        )
        .with_value(i64::from(status)),
    );
    let _ = recorder.incident(
        context,
        IncidentEvent::new(
            incident_kind::SESSION_UNAVAILABLE,
            IncidentSeverity::ERROR,
            code,
        )
        .with_flags(incident_flag::SOURCE_SESSION | incident_flag::SOURCE_DROP),
        i64::from(status),
    );
}

fn capture_backend(handle: &BackendDiagnosticHandle) -> SnapshotCapture {
    let snapshot = handle.try_snapshot();
    if !snapshot.session_available
        && !snapshot.open_state_available
        && !snapshot.response_queue_available
        && !snapshot.disk_map_available
    {
        return SnapshotCapture::unavailable(SNAPSHOT_UNAVAILABLE);
    }
    captured(backend_product_snapshot(snapshot))
}

fn capture_mounts(snapshot: NetworkMountDiagnosticSnapshot) -> SnapshotCapture {
    captured(ProductSnapshot::new(
        snapshot_kind::NETWORK_MOUNTS,
        vec![
            entry(1, snapshot.connection_count),
            entry(2, snapshot.connected_connection_count),
            entry(3, snapshot.mounted_disk_count),
            entry(4, snapshot.cached_disk_count),
            entry(5, snapshot.terminal_session_count),
            entry(6, snapshot.pending_cleanup_count),
            entry(7, snapshot.pending_data_changed_count),
        ],
    ))
}

fn capture_disk_session(session: &DiskSession) -> SnapshotCapture {
    captured(disk_session_product_snapshot(session, 0))
}

fn capture_cache(handle: &CacheDiagnosticHandle) -> SnapshotCapture {
    let snapshot = handle.try_snapshot();
    if !snapshot.cache_alive {
        return SnapshotCapture::unavailable(SNAPSHOT_UNAVAILABLE);
    }
    captured(cache_product_snapshot(snapshot, 0))
}

fn captured(snapshot: Result<ProductSnapshot, yddr::ProductEventCodecError>) -> SnapshotCapture {
    match snapshot {
        Ok(snapshot) => SnapshotCapture::Captured(snapshot),
        Err(_) => SnapshotCapture::failed(SNAPSHOT_ENCODING_FAILED),
    }
}

fn record_inline_snapshot(
    context: DiagnosticContext,
    snapshot: Result<ProductSnapshot, yddr::ProductEventCodecError>,
) {
    if let Ok(snapshot) = snapshot {
        let _ = product_recorder().snapshot(context, snapshot);
    }
}

fn backend_product_snapshot(
    snapshot: BackendDiagnosticSnapshot,
) -> Result<ProductSnapshot, yddr::ProductEventCodecError> {
    ProductSnapshot::new(
        snapshot_kind::BACKEND,
        vec![
            entry(1, snapshot.captured_micros),
            entry(2, snapshot.session_available),
            entry(3, snapshot.session_open),
            entry(4, snapshot.session_state),
            entry(5, snapshot.session_id),
            entry(6, snapshot.heartbeat_running),
            entry(7, snapshot.transport_ready),
            entry(8, snapshot.session_last_error),
            entry(9, snapshot.open_state_available),
            entry(10, snapshot.open_succeeded),
            entry(11, snapshot.open_status),
            entry(12, snapshot.open_win32_error),
            entry(13, snapshot.stop_requested),
            entry(14, snapshot.response_queue_available),
            entry(15, snapshot.response_queue_depth),
            entry(16, snapshot.event_queue_available),
            entry(17, snapshot.event_queue_depth),
            entry(18, snapshot.session_notice_queue_available),
            entry(19, snapshot.session_notice_queue_depth),
            entry(20, snapshot.disk_map_available),
            entry(21, snapshot.disk_map_count),
            entry(22, snapshot.disk_runtime_available_count),
            entry(23, snapshot.disk_runtime_unavailable_count),
            entry(24, snapshot.disk_running_count),
            entry(25, snapshot.appkernel_stats_available),
            entry(26, snapshot.heartbeat_sent),
            entry(27, snapshot.command_failures),
            entry(28, snapshot.protocol_failures),
            entry(29, snapshot.responses_queued),
            entry(30, snapshot.responses_dropped),
            entry(31, snapshot.session_notices_queued),
            entry(32, snapshot.session_notices_dropped),
        ],
    )
}

fn disk_session_product_snapshot(
    session: &DiskSession,
    flags: u32,
) -> Result<ProductSnapshot, yddr::ProductEventCodecError> {
    let session_snapshot = session.try_diagnostic_snapshot();
    let connection = session.connection().try_diagnostic_snapshot();
    let mut entries = disk_session_entries(session_snapshot);
    entries.extend(connection_entries(&connection));
    if let Some(transport) = connection.transport {
        entries.extend(transport_entries(transport));
    } else {
        entries.push(SnapshotEntry::new(48, 0));
    }
    Ok(ProductSnapshot::new(snapshot_kind::NETWORK_DISK_SESSION, entries)?.with_flags(flags))
}

fn connection_product_snapshot(
    kind: u32,
    connection: &GatewayConnectionDiagnosticSnapshot,
    flags: u32,
) -> Result<ProductSnapshot, yddr::ProductEventCodecError> {
    let mut entries = connection_entries(connection);
    if let Some(transport) = connection.transport {
        entries.extend(transport_entries(transport));
    } else {
        entries.push(SnapshotEntry::new(48, 0));
    }
    Ok(ProductSnapshot::new(kind, entries)?.with_flags(flags))
}

fn disk_session_entries(snapshot: DiskSessionDiagnosticSnapshot) -> Vec<SnapshotEntry> {
    vec![
        entry(1, snapshot.session_id),
        entry(2, snapshot.lifecycle_state),
        entry(3, snapshot.terminal_available),
        entry(4, snapshot.terminal),
        entry(5, snapshot.terminal_error_kind),
        entry(6, snapshot.connection_alive),
        entry(7, snapshot.session_active_available),
        entry(8, snapshot.session_active),
    ]
}

fn connection_entries(snapshot: &GatewayConnectionDiagnosticSnapshot) -> Vec<SnapshotEntry> {
    vec![
        entry(16, snapshot.captured_micros),
        entry(17, snapshot.connected),
        entry(18, snapshot.pending_available),
        entry(19, snapshot.pending_request_count),
        entry(20, snapshot.oldest_request_id),
        entry(21, snapshot.oldest_request_age_micros),
        entry(22, snapshot.oldest_request_operation),
        entry(23, snapshot.oldest_request_session_id),
        entry(24, snapshot.oldest_request_offset),
        entry(25, snapshot.oldest_request_length),
        entry(26, snapshot.lifecycle_available),
        entry(27, snapshot.lifecycle_closed),
        entry(28, snapshot.auth_in_flight),
        entry(29, snapshot.open_in_flight),
        entry(30, snapshot.active_session_count),
        entry(31, snapshot.auth_grant_count),
        entry(32, snapshot.notice_queue_depth),
        entry(33, snapshot.notice_handler_in_flight),
        entry(34, snapshot.response_handler_in_flight),
        entry(35, snapshot.heartbeat_request_id),
        entry(36, snapshot.heartbeat_sent_age_micros),
        entry(37, snapshot.heartbeat_deadline_remaining_micros),
        entry(38, snapshot.last_heartbeat_response_age_micros),
        entry(39, snapshot.transport.is_some()),
    ]
}

fn transport_entries(snapshot: TransportDiagnosticSnapshot) -> Vec<SnapshotEntry> {
    vec![
        entry(48, true),
        entry(49, snapshot.captured_micros),
        entry(50, snapshot.connected),
        entry(51, snapshot.queue_available),
        entry(52, snapshot.queue_closed),
        entry(53, snapshot.heartbeat_queue_depth),
        entry(54, snapshot.urgent_queue_depth),
        entry(55, snapshot.normal_queue_depth),
        entry(56, snapshot.oldest_heartbeat_age_micros),
        entry(57, snapshot.oldest_urgent_age_micros),
        entry(58, snapshot.oldest_normal_age_micros),
        entry(59, snapshot.current_frame_priority),
        entry(60, snapshot.current_frame_length),
        entry(61, snapshot.current_frame_sent),
        entry(62, snapshot.current_frame_age_micros),
        entry(63, snapshot.tls_output_pending),
        entry(64, snapshot.decoder_buffered_bytes),
        entry(65, snapshot.inbound_pending),
        entry(66, snapshot.driver_state),
        entry(67, snapshot.last_read_progress_age_micros),
        entry(68, snapshot.last_write_progress_age_micros),
    ]
}

fn cache_product_snapshot(
    snapshot: CacheDiagnosticSnapshot,
    flags: u32,
) -> Result<ProductSnapshot, yddr::ProductEventCodecError> {
    Ok(ProductSnapshot::new(
        snapshot_kind::CACHE,
        vec![
            entry(1, snapshot.cache_alive),
            entry(2, snapshot.state_available),
            entry(3, snapshot.dirty_block_count),
            entry(4, snapshot.active_temp_op_count),
            entry(5, snapshot.pre_write_count),
            entry(6, snapshot.temp_live_count),
            entry(7, snapshot.temp_flush_in_flight_count),
            entry(8, snapshot.foreground_dirty_eviction_waiters),
            entry(9, snapshot.force_flush_requested),
            entry(10, snapshot.stop_requested),
            entry(11, snapshot.job_queues_available),
            entry(12, snapshot.exec_queue_depth),
            entry(13, snapshot.send_queue_depth),
            entry(14, snapshot.oldest_exec_job_age_micros),
            entry(15, snapshot.oldest_send_job_age_micros),
            entry(16, snapshot.heavy_io_available),
            entry(17, snapshot.heavy_io_global_in_flight),
            entry(18, snapshot.heavy_io_temp_local_in_flight),
            entry(19, snapshot.heavy_io_right_in_flight),
        ],
    )?
    .with_flags(flags))
}

fn entry(field_id: u32, value: impl SnapshotValue) -> SnapshotEntry {
    SnapshotEntry::new(field_id, value.snapshot_value())
}

trait SnapshotValue {
    fn snapshot_value(self) -> i64;
}

impl SnapshotValue for bool {
    fn snapshot_value(self) -> i64 {
        i64::from(self)
    }
}

impl SnapshotValue for u8 {
    fn snapshot_value(self) -> i64 {
        i64::from(self)
    }
}

impl SnapshotValue for u16 {
    fn snapshot_value(self) -> i64 {
        i64::from(self)
    }
}

impl SnapshotValue for u32 {
    fn snapshot_value(self) -> i64 {
        i64::from(self)
    }
}

impl SnapshotValue for u64 {
    fn snapshot_value(self) -> i64 {
        i64::try_from(self).unwrap_or(i64::MAX)
    }
}

impl SnapshotValue for i32 {
    fn snapshot_value(self) -> i64 {
        i64::from(self)
    }
}

impl SnapshotValue for i64 {
    fn snapshot_value(self) -> i64 {
        self
    }
}

fn saturating_u64(value: usize) -> u64 {
    u64::try_from(value).unwrap_or(u64::MAX)
}

fn network_error_code(error: &NetworkClientError) -> u32 {
    match error {
        NetworkClientError::InvalidArgument(_) => 1,
        NetworkClientError::InvalidState(_) => 2,
        NetworkClientError::UnauthorizedDisk { .. } => 3,
        NetworkClientError::OpenRejected => 4,
        NetworkClientError::InvalidIo(_) => 5,
        NetworkClientError::IoFailed => 6,
        NetworkClientError::SessionUnavailable => 7,
        NetworkClientError::AlreadyConnected => 8,
        NetworkClientError::PendingRequestConflict { .. } => 9,
        NetworkClientError::UnknownPendingRequest { .. } => 10,
        NetworkClientError::Protocol(_) => 11,
        NetworkClientError::Transport(_) => 12,
        NetworkClientError::Crypto(_) => 13,
        NetworkClientError::Unimplemented(_) => 14,
    }
}

fn cache_error_code(error: &CacheError) -> u32 {
    match error {
        CacheError::InvalidConfig(_) => 1,
        CacheError::InvalidRange { .. } => 2,
        CacheError::BufferTooSmall { .. } => 3,
        CacheError::ArithmeticOverflow(_) => 4,
        CacheError::InvalidBlockDataLength { .. } => 5,
        CacheError::InvalidValidLength { .. } => 6,
        CacheError::MisalignedRightIo { .. } => 7,
        CacheError::TempIo { .. } => 8,
        CacheError::RightIo { .. } => 9,
        CacheError::TimedOut { .. } => 10,
        CacheError::ResidentBlockAlreadyExists { .. } => 11,
        CacheError::InvariantViolation(_) => 12,
        CacheError::Stopped => 13,
        CacheError::NotImplemented => 14,
    }
}

#[cfg(test)]
mod tests {
    use super::NetworkMountDiagnosticSnapshot;
    use super::capture_mounts;
    use yddr::SnapshotCapture;

    #[test]
    fn mount_snapshot_has_stable_numeric_fields() {
        let capture = capture_mounts(NetworkMountDiagnosticSnapshot {
            connection_count: 1,
            connected_connection_count: 1,
            mounted_disk_count: 2,
            cached_disk_count: 1,
            terminal_session_count: 1,
            pending_cleanup_count: 1,
            pending_data_changed_count: 0,
        });
        let SnapshotCapture::Captured(snapshot) = capture else {
            panic!("mount snapshot should be captured");
        };
        assert_eq!(snapshot.entries().len(), 7);
        assert_eq!(snapshot.entries()[2].value, 2);
    }
}
