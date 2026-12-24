use backend_rust::BackendDiagnosticHandle;
use backend_rust::BackendDiagnosticSnapshot;
use cache::CacheDiagnosticHandle;
use cache::CacheDiagnosticSnapshot;
use cache::CacheError;
use network_core::ConnectionDiagnosticSnapshot;
use network_core::DiskSession;
use network_core::DiskSessionDiagnosticSnapshot;
use network_core::NetworkClientError;
use network_core::NetworkDisconnectDiagnostic;
use network_core::TransportDiagnosticSnapshot;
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

use crate::operation::cache_error_code;
use crate::operation::connection_action;
use crate::operation::io_action;
use crate::operation::is_enabled;
use crate::operation::network_error_code;
use crate::operation::session_action;

const SNAPSHOT_UNAVAILABLE: i64 = 1;
const SNAPSHOT_ENCODING_FAILED: i64 = 2;

const DROP_ACTION_TERMINAL_MEDIA: u16 = 1;

#[derive(Default)]
pub struct SnapshotRegistrations {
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
pub struct NetworkMountDiagnosticSnapshot {
    pub connection_count: u32,
    pub connected_connection_count: u32,
    pub mounted_disk_count: u32,
    pub cached_disk_count: u32,
    pub terminal_session_count: u32,
    pub pending_cleanup_count: u32,
    pub pending_data_changed_count: u32,
}

pub fn register_host_snapshot_providers<F, H>(backend: H, mounts: F) -> SnapshotRegistrations
where
    F: Fn() -> Option<NetworkMountDiagnosticSnapshot> + Send + Sync + 'static,
    H: Fn() -> Option<BackendDiagnosticHandle> + Send + Sync + 'static,
{
    let mut registrations = SnapshotRegistrations::default();
    registrations.register(
        snapshot_source::BACKEND,
        snapshot_kind::BACKEND,
        move |_| match backend() {
            Some(handle) => capture_backend(&handle),
            None => SnapshotCapture::unavailable(SNAPSHOT_UNAVAILABLE),
        },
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

pub fn register_network_media_snapshot_providers(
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

pub fn record_network_disconnect(diagnostic: NetworkDisconnectDiagnostic) {
    if !is_enabled() {
        return;
    }
    let reason_kind = diagnostic.reason_kind;
    let recorder = product_recorder();
    let context = recorder.new_operation_context();
    let _ = recorder.instant(
        EventPriority::Critical,
        context,
        RuntimePoint::new(
            runtime_boundary::CONNECTION_LIFECYCLE,
            connection_action::DISCONNECTED,
        )
        .with_value(i64::from(reason_kind)),
    );
    let incident = recorder.incident(
        context,
        IncidentEvent::new(
            incident_kind::TRANSPORT_FAILURE,
            IncidentSeverity::ERROR,
            u64::from(reason_kind),
        )
        .with_flags(incident_flag::SOURCE_TRANSPORT),
        i64::from(reason_kind),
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

pub fn record_network_io_failure(
    session: &DiskSession,
    error: &NetworkClientError,
    write: bool,
    offset: u64,
    length: usize,
) {
    if !is_enabled() {
        return;
    }
    let error_code = network_error_code(error);
    let recorder = product_recorder();
    let context = recorder.new_operation_context();
    let _ = recorder.instant(
        EventPriority::Critical,
        context,
        RuntimePoint::new(
            runtime_boundary::IO,
            if write {
                io_action::WRITE
            } else {
                io_action::READ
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

pub fn record_cache_failure(
    cache: CacheDiagnosticHandle,
    error: &CacheError,
    write: bool,
    offset: u64,
    length: usize,
) {
    if !is_enabled() {
        return;
    }
    let error_code = cache_error_code(error);
    let recorder = product_recorder();
    let context = recorder.new_operation_context();
    let _ = recorder.instant(
        EventPriority::Critical,
        context,
        RuntimePoint::new(
            runtime_boundary::IO,
            if write {
                io_action::CACHE_WRITE
            } else {
                io_action::CACHE_READ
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

pub fn record_terminal_drop_decision(error: &NetworkClientError) {
    if !is_enabled() {
        return;
    }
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

pub fn record_remote_session_close(reason_code: u16) {
    if !is_enabled() {
        return;
    }
    let recorder = product_recorder();
    let context = recorder.new_operation_context();
    let _ = recorder.instant(
        EventPriority::Critical,
        context,
        RuntimePoint::new(
            runtime_boundary::SESSION_LIFECYCLE,
            session_action::REMOTE_CLOSE,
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

pub fn record_appkernel_session_broken(status: i32) {
    if !is_enabled() {
        return;
    }
    let code = u64::from(status.unsigned_abs());
    let recorder = product_recorder();
    let context = recorder.new_operation_context();
    let _ = recorder.instant(
        EventPriority::Critical,
        context,
        RuntimePoint::new(
            runtime_boundary::SESSION_LIFECYCLE,
            session_action::APPKERNEL_BROKEN,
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
    let Some(snapshot) = handle.try_snapshot() else {
        return SnapshotCapture::unavailable(SNAPSHOT_UNAVAILABLE);
    };
    if !snapshot.session_available && !snapshot.disk_map_available {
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
            entry(4, snapshot.session_id),
            entry(5, snapshot.heartbeat_running),
            entry(6, snapshot.transport_ready),
            entry(7, snapshot.session_last_error),
            entry(8, snapshot.closing),
            entry(9, snapshot.broken),
            entry(10, snapshot.stop_requested),
            entry(11, snapshot.event_queue_available),
            entry(12, saturating_u64(snapshot.event_queue_depth)),
            entry(13, saturating_u64(snapshot.event_queue_capacity)),
            entry(14, snapshot.disk_map_available),
            entry(15, saturating_u64(snapshot.disk_count)),
            entry(16, saturating_u64(snapshot.disk_running_count)),
            entry(17, saturating_u64(snapshot.pending_write_fragments_total)),
            entry(18, snapshot.appkernel_stats_available),
            entry(19, snapshot.heartbeat_sent),
            entry(20, snapshot.command_failures),
            entry(21, snapshot.protocol_failures),
            entry(22, snapshot.responses_queued),
            entry(23, snapshot.responses_dropped),
            entry(24, snapshot.session_notices_queued),
            entry(25, snapshot.session_notices_dropped),
            entry(26, snapshot.responses_observed),
        ],
    )
}

fn disk_session_product_snapshot(
    session: &DiskSession,
    flags: u32,
) -> Result<ProductSnapshot, yddr::ProductEventCodecError> {
    let snapshot = session.diagnostic_snapshot();
    let entries = disk_session_snapshot_entries(&snapshot);
    Ok(ProductSnapshot::new(snapshot_kind::NETWORK_DISK_SESSION, entries)?.with_flags(flags))
}

fn disk_session_snapshot_entries(snapshot: &DiskSessionDiagnosticSnapshot) -> Vec<SnapshotEntry> {
    let mut entries = disk_session_entries(snapshot);
    entries.extend(connection_entries(&snapshot.connection));
    push_connection_transport_entries(&mut entries, &snapshot.connection);
    entries
}

fn connection_product_snapshot(
    kind: u32,
    connection: &ConnectionDiagnosticSnapshot,
    flags: u32,
) -> Result<ProductSnapshot, yddr::ProductEventCodecError> {
    let mut entries = connection_entries(connection);
    push_connection_transport_entries(&mut entries, connection);
    Ok(ProductSnapshot::new(kind, entries)?.with_flags(flags))
}

fn push_connection_transport_entries(
    entries: &mut Vec<SnapshotEntry>,
    connection: &ConnectionDiagnosticSnapshot,
) {
    if let Some(transport) = &connection.transport {
        entries.extend(transport_entries(transport));
    } else {
        entries.push(SnapshotEntry::new(48, 0));
    }
}

fn disk_session_entries(snapshot: &DiskSessionDiagnosticSnapshot) -> Vec<SnapshotEntry> {
    vec![
        entry(1, snapshot.session_id),
        entry(2, snapshot.lifecycle_state.code()),
        entry(3, snapshot.terminal_available),
        entry(4, snapshot.terminal),
        entry(5, snapshot.terminal_error_kind),
        entry(6, snapshot.connection_alive),
        entry(7, snapshot.session_active_available),
        entry(8, snapshot.session_active),
        entry(9, snapshot.reconnect_enabled),
        entry(10, snapshot.reconnect_state),
        entry(11, snapshot.reconnect_generation),
        entry(12, snapshot.reconnect_attempt_count),
        entry(13, snapshot.reconnect_blocked_io),
    ]
}

fn connection_entries(snapshot: &ConnectionDiagnosticSnapshot) -> Vec<SnapshotEntry> {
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

fn transport_entries(snapshot: &TransportDiagnosticSnapshot) -> Vec<SnapshotEntry> {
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
            entry(4, snapshot.flush_pending_range_count),
            entry(5, snapshot.flush_pending_limit_bytes),
            entry(6, snapshot.flush_pending_bytes),
            entry(7, snapshot.flush_inflight_range_count),
            entry(8, snapshot.flush_inflight_bytes),
            entry(9, snapshot.force_flush_requested),
            entry(10, snapshot.stop_requested),
            entry(11, snapshot.job_queues_available),
            entry(12, snapshot.exec_queue_depth),
            entry(13, snapshot.send_queue_depth),
            entry(14, snapshot.oldest_exec_job_age_micros),
            entry(15, snapshot.oldest_send_job_age_micros),
            entry(16, snapshot.heavy_io_available),
            entry(17, snapshot.heavy_io_in_flight),
            entry(18, 0u64),
            // 所有在途 I/O 都是后端 I/O；保留既有诊断字段号。
            entry(19, snapshot.heavy_io_in_flight),
            entry(20, snapshot.flush_due_range_count),
            entry(21, snapshot.flush_oldest_pending_age_micros),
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

#[cfg(test)]
mod tests {
    use super::NetworkMountDiagnosticSnapshot;
    use super::capture_mounts;
    use super::connection_entries;
    use super::connection_product_snapshot;
    use super::disk_session_entries;
    use super::disk_session_snapshot_entries;
    use super::transport_entries;
    use network_core::ConnectionDiagnosticSnapshot;
    use network_core::DiskSessionDiagnosticSnapshot;
    use network_core::LogicalSessionId;
    use network_core::SessionLifecycleState;
    use network_core::TransportDiagnosticSnapshot;
    use yddr::SnapshotCapture;
    use yddr::SnapshotEntry;
    use yddr::snapshot_flag;
    use yddr::snapshot_kind;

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

    #[test]
    fn disk_session_entries_map_all_session_fields() {
        let snapshot = disk_session_snapshot(None);
        let entries = disk_session_entries(&snapshot);
        assert_eq!(
            entry_pairs(&entries),
            vec![
                (1, 101),
                (2, 2),
                (3, 1),
                (4, 0),
                (5, 5),
                (6, 1),
                (7, 1),
                (8, 1),
                (9, 1),
                (10, 1),
                (11, 7),
                (12, 8),
                (13, 9),
            ]
        );
    }

    #[test]
    fn connection_entries_map_all_gateway_fields() {
        let connection = connection_snapshot(Some(transport_snapshot()));
        let entries = connection_entries(&connection);
        assert_eq!(
            entry_pairs(&entries),
            vec![
                (16, 160),
                (17, 1),
                (18, 1),
                (19, 190),
                (20, 200),
                (21, 210),
                (22, 220),
                (23, 230),
                (24, 240),
                (25, 250),
                (26, 1),
                (27, 0),
                (28, 1),
                (29, 0),
                (30, 300),
                (31, 310),
                (32, 320),
                (33, 1),
                (34, 0),
                (35, 350),
                (36, 360),
                (37, -370),
                (38, 380),
                (39, 1),
            ]
        );
    }

    #[test]
    fn transport_entries_map_all_transport_fields() {
        let transport = transport_snapshot();
        let entries = transport_entries(&transport);
        assert_eq!(
            entry_pairs(&entries),
            vec![
                (48, 1),
                (49, 490),
                (50, 1),
                (51, 1),
                (52, 0),
                (53, 530),
                (54, 540),
                (55, 550),
                (56, 560),
                (57, 570),
                (58, 580),
                (59, 59),
                (60, 600),
                (61, 610),
                (62, 620),
                (63, 1),
                (64, 640),
                (65, 650),
                (66, 66),
                (67, 670),
                (68, 680),
            ]
        );
    }

    #[test]
    fn disk_session_snapshot_contains_complete_stable_field_ids() {
        let snapshot = disk_session_snapshot(Some(transport_snapshot()));
        let entries = disk_session_snapshot_entries(&snapshot);
        let expected_ids = (1..=13).chain(16..=39).chain(48..=68).collect::<Vec<_>>();
        assert_eq!(
            entries
                .iter()
                .map(|entry| entry.field_id)
                .collect::<Vec<_>>(),
            expected_ids
        );
        assert_eq!(entries[0].value, 101, "field 1 keeps snapshot.session_id");
        assert_eq!(entry_value(&entries, 16), 160);
        assert_eq!(entry_value(&entries, 39), 1);
        assert_eq!(entry_value(&entries, 48), 1);
        assert_eq!(entry_value(&entries, 68), 680);
    }

    #[test]
    fn missing_transport_still_writes_field_48_as_zero() {
        let connection = connection_snapshot(None);
        let entries = connection_product_snapshot(
            snapshot_kind::NETWORK_CONNECTION,
            &connection,
            snapshot_flag::INCIDENT_START,
        )
        .expect("connection snapshot should encode");
        let expected_ids = (16..=39).chain(std::iter::once(48)).collect::<Vec<_>>();
        assert_eq!(
            entries
                .entries()
                .iter()
                .map(|entry| entry.field_id)
                .collect::<Vec<_>>(),
            expected_ids
        );
        assert_eq!(entry_value(entries.entries(), 48), 0);
        assert_eq!(entries.snapshot_kind(), snapshot_kind::NETWORK_CONNECTION);
        assert_eq!(entries.flags(), snapshot_flag::INCIDENT_START);

        let session_entries = disk_session_snapshot_entries(&disk_session_snapshot(None));
        let session_expected_ids = (1..=13)
            .chain(16..=39)
            .chain(std::iter::once(48))
            .collect::<Vec<_>>();
        assert_eq!(
            session_entries
                .iter()
                .map(|entry| entry.field_id)
                .collect::<Vec<_>>(),
            session_expected_ids
        );
        assert_eq!(entry_value(&session_entries, 48), 0);
    }

    fn disk_session_snapshot(
        transport: Option<TransportDiagnosticSnapshot>,
    ) -> DiskSessionDiagnosticSnapshot {
        DiskSessionDiagnosticSnapshot {
            session_id: 101,
            logical_session_id: LogicalSessionId::new(202),
            wire_session_id: Some(303),
            lifecycle_state: SessionLifecycleState::Ready,
            terminal_available: true,
            terminal: false,
            terminal_error_kind: 5,
            connection_alive: true,
            session_active_available: true,
            session_active: true,
            reconnect_enabled: true,
            reconnect_state: 1,
            reconnect_generation: 7,
            reconnect_attempt_count: 8,
            reconnect_blocked_io: 9,
            connection: connection_snapshot(transport),
        }
    }

    fn connection_snapshot(
        transport: Option<TransportDiagnosticSnapshot>,
    ) -> ConnectionDiagnosticSnapshot {
        ConnectionDiagnosticSnapshot {
            captured_micros: 160,
            connected: true,
            pending_available: true,
            pending_request_count: 190,
            oldest_request_id: 200,
            oldest_request_age_micros: 210,
            oldest_request_operation: 220,
            oldest_request_session_id: 230,
            oldest_request_offset: 240,
            oldest_request_length: 250,
            lifecycle_available: true,
            lifecycle_closed: false,
            auth_in_flight: true,
            open_in_flight: false,
            active_session_count: 300,
            auth_grant_count: 310,
            notice_queue_depth: 320,
            notice_handler_in_flight: true,
            response_handler_in_flight: false,
            heartbeat_request_id: 350,
            heartbeat_sent_age_micros: 360,
            heartbeat_deadline_remaining_micros: -370,
            last_heartbeat_response_age_micros: 380,
            transport,
        }
    }

    fn transport_snapshot() -> TransportDiagnosticSnapshot {
        TransportDiagnosticSnapshot {
            captured_micros: 490,
            connected: true,
            queue_available: true,
            queue_closed: false,
            heartbeat_queue_depth: 530,
            urgent_queue_depth: 540,
            normal_queue_depth: 550,
            oldest_heartbeat_age_micros: 560,
            oldest_urgent_age_micros: 570,
            oldest_normal_age_micros: 580,
            current_frame_priority: 59,
            current_frame_length: 600,
            current_frame_sent: 610,
            current_frame_age_micros: 620,
            tls_output_pending: true,
            decoder_buffered_bytes: 640,
            inbound_pending: 650,
            driver_state: 66,
            last_read_progress_age_micros: 670,
            last_write_progress_age_micros: 680,
            read_bytes: 690,
            write_bytes: 700,
            estimated_bandwidth_bytes_per_second: 710,
        }
    }

    fn entry_pairs(entries: &[SnapshotEntry]) -> Vec<(u32, i64)> {
        entries
            .iter()
            .map(|entry| (entry.field_id, entry.value))
            .collect()
    }

    fn entry_value(entries: &[SnapshotEntry], field_id: u32) -> i64 {
        entries
            .iter()
            .find(|entry| entry.field_id == field_id)
            .unwrap_or_else(|| panic!("missing snapshot field {field_id}"))
            .value
    }
}
