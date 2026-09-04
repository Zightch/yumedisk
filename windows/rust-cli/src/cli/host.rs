use std::collections::BTreeMap;
use std::collections::BTreeSet;
use std::path::PathBuf;
use std::sync::Arc;
use std::sync::Mutex;
use std::sync::TryLockError;

use backend_rust::BackendContext;
use backend_rust::BackendStatsSnapshot;
use backend_rust::DEFAULT_SECTOR_SIZE;
use backend_rust::DebugSnapshot;
use backend_rust::DiskConfig;
use backend_rust::ManagedDiskEvent;
use backend_rust::ManagedDiskResponse;
use backend_rust::ManagedDiskResponseType;
use backend_rust::ManagedDiskSnapshot;
use backend_rust::ManagedSessionNotice;
use backend_rust::ManagedSessionNoticeType;
use backend_rust::Media;
use backend_rust::YUMEDISK_MAX_TARGETS;
use backend_rust::YUMEDISK_MAX_USABLE_TARGET_ID;
use network_core::client::AuthCredentials;
use network_core::client::ConnectionAuthenticator;
use network_core::client::DiskSession;
use network_core::client::EndpointKey;
use network_core::client::GatewayConnection;
use network_core::client::GatewayRuntime;
use network_core::client::LogicalSessionId;
use network_core::client::MatrixEvent;
use network_core::client::MatrixRuntime;
use network_core::client::NetworkClientError;
use network_core::client::ReconnectPolicy;
use network_core::client::SessionCloseNotice;
use network_core::client::SessionDataChangedNotice;
use network_core::client::SessionDescriber;
use network_core::client::SessionOpener;
use network_core::config::NetworkRuntimeConfig;
use network_core::config::NetworkRuntimeConfigHandle;
use network_core::config::ServerUrl;
use network_core::protocol::SESSION_CLOSE_REASON_NORMAL_CLOSE;

use crate::NetworkCacheDefaults;
use crate::NetworkMedia;
use crate::cli::local::LocalBindingKind;
use crate::cli::local::RawFileMedia;
use crate::cli::local::RawFileMediaError;
use crate::cli::local::SharedMemoryRegistry;
use crate::cli::local::SharedMemorySnapshot;
use crate::diagnostics::NetworkMountDiagnosticSnapshot;
use crate::diagnostics::SnapshotRegistrations;

pub type AppResult<T> = Result<T, String>;

#[derive(Debug, Clone)]
pub struct CreateLocalDiskRequest {
    pub source: CreateLocalDiskSource,
    pub read_only: bool,
    pub read_split_bytes: u32,
    pub target_id: Option<u32>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum CreateLocalDiskSource {
    SizeMib(u64),
    SharedMemoryId(u64),
    FilePath(String),
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum RemoveTargetSelector {
    All,
    One(u32),
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum RemoveSharedMemorySelector {
    All,
    One(u64),
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct CreateSharedMemoryResult {
    pub smid: u64,
    pub size_bytes: u64,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct NetworkMountResult {
    pub target_id: u32,
    pub server_url: String,
    pub disk_id: String,
    pub session_id: u64,
    pub disk_size_bytes: u64,
    pub read_only: bool,
    pub cache_enabled: bool,
    pub reconnect_enabled: bool,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct HostManagedDiskEvent {
    pub event: ManagedDiskEvent,
    pub preserved_smid: Option<u64>,
}

#[derive(Debug, Clone)]
struct MountedNetworkDisk {
    server_url: String,
    disk_id: String,
    remote_backend_id: [u8; 16],
    session: DiskSession,
    disk_size_bytes: u64,
    read_only: bool,
    cache_enabled: bool,
    reconnect_enabled: bool,
}

#[derive(Debug, Default, Clone)]
struct NetworkMountRegistry {
    state: Arc<Mutex<NetworkMountState>>,
}

#[derive(Debug, Default)]
struct NetworkMountState {
    connections: BTreeMap<String, Arc<GatewayConnection>>,
    runtimes: BTreeMap<String, GatewayRuntime>,
    mounted: BTreeMap<u32, MountedNetworkDisk>,
    pending_cleanup_targets: BTreeSet<u32>,
    pending_data_changed_targets: BTreeSet<u32>,
    matrix: MatrixRuntime,
}

pub struct CliHost {
    context: BackendContext,
    shared_memory: SharedMemoryRegistry,
    network_mounts: NetworkMountRegistry,
    network_cache_defaults: NetworkCacheDefaults,
    network_runtime_config: NetworkRuntimeConfig,
    _diagnostic_registrations: SnapshotRegistrations,
}

impl CliHost {
    pub fn open() -> AppResult<Self> {
        let context = BackendContext::new();
        if !context.open() {
            let error = context
                .snapshot_log_lines()
                .last()
                .cloned()
                .unwrap_or_else(|| "open-failed".to_string());
            return Err(error);
        }

        let network_mounts = NetworkMountRegistry::default();
        let diagnostic_mounts = network_mounts.clone();
        let diagnostic_registrations = crate::diagnostics::register_host_snapshot_providers(
            context.diagnostic_handle(),
            move || diagnostic_mounts.try_diagnostic_snapshot(),
        );

        Ok(Self {
            context,
            shared_memory: SharedMemoryRegistry::default(),
            network_mounts,
            network_cache_defaults: NetworkCacheDefaults::default(),
            network_runtime_config: NetworkRuntimeConfig::default(),
            _diagnostic_registrations: diagnostic_registrations,
        })
    }

    pub fn shutdown(&mut self) {
        self.network_mounts.close_sessions();
        self.remove_all_disks_for_shutdown();
        self.context.close();
        self.network_mounts.clear();
    }

    pub fn query_session_state_text(&self) -> String {
        self.context.query_session_state_text()
    }

    pub fn snapshot_managed_disks(&self) -> Vec<ManagedDiskSnapshot> {
        self.context.snapshot_managed_disks()
    }

    pub fn network_cache_defaults(&self) -> NetworkCacheDefaults {
        self.network_cache_defaults
    }

    pub fn set_network_cache_defaults(&mut self, defaults: NetworkCacheDefaults) {
        self.network_cache_defaults = defaults;
    }

    pub fn network_runtime_config(&self) -> NetworkRuntimeConfig {
        self.network_runtime_config
    }

    pub fn set_network_runtime_config(&mut self, config: NetworkRuntimeConfig) {
        self.network_runtime_config = config;
        self.network_mounts.set_runtime_config(config);
    }

    pub fn query_backend_stats(&self) -> AppResult<BackendStatsSnapshot> {
        let mut stats = BackendStatsSnapshot::default();
        let mut error_text = String::new();
        if !self
            .context
            .query_backend_stats(&mut stats, Some(&mut error_text))
        {
            if error_text.is_empty() {
                error_text = "stats-query-failed".to_string();
            }
            return Err(error_text);
        }
        Ok(stats)
    }

    pub fn query_debug_snapshot(&self) -> AppResult<DebugSnapshot> {
        let mut snapshot = DebugSnapshot::default();
        let mut error_text = String::new();
        if !self
            .context
            .query_debug_snapshot(&mut snapshot, Some(&mut error_text))
        {
            if error_text.is_empty() {
                error_text = "debug-query-failed".to_string();
            }
            return Err(error_text);
        }
        Ok(snapshot)
    }

    pub fn create_shared_memory(&mut self, size_mib: u64) -> AppResult<CreateSharedMemoryResult> {
        let size_bytes = mib_to_bytes(size_mib)?;
        let smid = self.shared_memory.create_shared_memory(size_bytes)?;
        Ok(CreateSharedMemoryResult { smid, size_bytes })
    }

    pub fn create_local_disk(&mut self, request: CreateLocalDiskRequest) -> AppResult<u32> {
        let CreateLocalDiskRequest {
            source,
            read_only,
            read_split_bytes,
            target_id,
        } = request;
        let target_id = target_id.unwrap_or_else(|| self.context.find_first_free_target());
        if target_id >= YUMEDISK_MAX_TARGETS {
            return Err("no-free-target".to_string());
        }

        let (media, disk_size_bytes, source_read_only, binding) = match source {
            CreateLocalDiskSource::SizeMib(size_mib) => {
                let size_bytes = mib_to_bytes(size_mib)?;
                let (media, prepared_size, binding) =
                    self.shared_memory.prepare_dedicated_media(size_bytes)?;
                (
                    Box::new(media) as Box<dyn Media>,
                    prepared_size,
                    false,
                    Some(binding),
                )
            }
            CreateLocalDiskSource::SharedMemoryId(smid) => {
                let (media, size_bytes) = self.shared_memory.prepare_shared_media(smid)?;
                (
                    Box::new(media) as Box<dyn Media>,
                    size_bytes,
                    false,
                    Some(LocalBindingKind::Shared { smid }),
                )
            }
            CreateLocalDiskSource::FilePath(file_path) => {
                let media = open_raw_file_media(&file_path, read_only)?;
                let size_bytes = media.size_bytes();
                let source_read_only = media.read_only();
                (
                    Box::new(media) as Box<dyn Media>,
                    size_bytes,
                    source_read_only,
                    None,
                )
            }
        };
        let disk_config = DiskConfig {
            target_id,
            disk_size_bytes,
            read_only: read_only || source_read_only,
            read_split_bytes,
            ..DiskConfig::default()
        };

        let mut error_text = String::new();
        if !self
            .context
            .create_managed_disk(disk_config, media, Some(&mut error_text))
        {
            if error_text.is_empty() {
                error_text = "create-failed".to_string();
            }
            return Err(error_text);
        }

        if let Some(binding) = binding {
            if let Err(error) = self
                .shared_memory
                .register_target_binding(target_id, binding)
            {
                let mut remove_error = String::new();
                let _ = self
                    .context
                    .remove_managed_disk_with_media(target_id, Some(&mut remove_error));
                return Err(error);
            }
        }
        Ok(target_id)
    }

    pub fn mount_network_disk(
        &mut self,
        server_url: &str,
        claim_code: &str,
        target_id: Option<u32>,
        cache_enabled: bool,
        reconnect_enabled: bool,
    ) -> AppResult<NetworkMountResult> {
        let server_url = ServerUrl::parse(server_url).map_err(|error| error.to_string())?;
        let target_id = target_id.unwrap_or_else(|| self.context.find_first_free_target());
        if target_id > YUMEDISK_MAX_USABLE_TARGET_ID {
            return Err("no-free-target".to_string());
        }

        let reconnect_credentials = if reconnect_enabled {
            Some(AuthCredentials::from_claim_code(claim_code).map_err(|error| error.to_string())?)
        } else {
            None
        };

        let connection = self
            .network_mounts
            .acquire_connection(&server_url)
            .map_err(|error| error.to_string())?;
        let runtime = self
            .network_mounts
            .runtime_for_connection(server_url.as_str(), &connection)
            .ok_or_else(|| "network runtime unavailable".to_string())?;
        let claim_code = claim_code.to_string();
        let (auth, session_id, metadata) = runtime
            .run_control(|| {
                let authenticator = ConnectionAuthenticator::new(Arc::clone(&connection));
                let auth = match reconnect_credentials.as_ref() {
                    Some(credentials) => authenticator.authenticate_with_credentials(credentials),
                    None => authenticator.authenticate(&claim_code),
                }?;
                let session_id = SessionOpener::new(Arc::clone(&connection)).open(&auth)?;
                let metadata =
                    match SessionDescriber::new(Arc::clone(&connection)).describe(session_id) {
                        Ok(metadata) => metadata,
                        Err(error) => {
                            let _ = connection.send_session_close_notice(SessionCloseNotice {
                                session_id,
                                reason_code: SESSION_CLOSE_REASON_NORMAL_CLOSE,
                            });
                            connection.discard_session(session_id);
                            return Err(error);
                        }
                    };
                Ok::<_, NetworkClientError>((auth, session_id, metadata))
            })
            .map_err(|error| error.to_string())?;
        let runtime_config = NetworkRuntimeConfigHandle::new(self.network_runtime_config);
        let initial_session =
            DiskSession::new(Arc::clone(&connection), session_id, runtime_config.clone()).map_err(
                |error| {
                    let _ = connection.close();
                    error.to_string()
                },
            )?;
        self.network_mounts
            .ensure_unique_mount(server_url.as_str(), auth.disk_id(), metadata.backend_id)
            .map_err(|error| {
                if close_session_for_cleanup(&initial_session) {
                    self.network_mounts
                        .release_connection_after_session_close(&connection);
                }
                error
            })?;

        self.network_mounts
            .register_matrix_session(target_id, &server_url, reconnect_enabled)?;

        let session = match reconnect_credentials {
            Some(credentials) => DiskSession::new_with_auto_reconnect_in_runtime(
                Arc::clone(&connection),
                session_id,
                runtime_config,
                credentials,
                metadata,
                runtime.clone(),
            ),
            None => Ok(initial_session.clone()),
        }
        .map_err(|error: NetworkClientError| {
            let _ = close_session_for_cleanup(&initial_session);
            self.network_mounts
                .release_connection_after_session_close(&connection);
            error.to_string()
        })?;

        let cache_defaults = self.network_cache_defaults;
        let media = NetworkMedia::bind(
            auth.disk_id().to_string(),
            session.clone(),
            metadata,
            cache_enabled,
            cache_defaults,
        )
        .map_err(|error| {
            if close_session_for_cleanup(&session) {
                self.network_mounts
                    .release_connection_after_session_close(&connection);
            }
            error.to_string()
        })?
        .with_invalidation_handler(self.network_mounts.cleanup_marker(target_id));

        let mounted = MountedNetworkDisk::new(
            server_url.to_string(),
            auth.disk_id().to_string(),
            metadata.backend_id,
            session.clone(),
            metadata.disk_size_bytes,
            metadata.read_only,
            media.cache_enabled(),
            reconnect_enabled,
        );

        let disk_config = DiskConfig {
            target_id,
            disk_size_bytes: metadata.disk_size_bytes,
            read_only: metadata.read_only,
            read_split_bytes: 0,
            ..DiskConfig::default()
        };

        let mut error_text = String::new();
        let boxed_media: Box<dyn Media> = Box::new(media);
        if !self
            .context
            .create_managed_disk(disk_config, boxed_media, Some(&mut error_text))
        {
            self.network_mounts.clear_cleanup_mark(target_id);
            if close_session_for_cleanup(&session) {
                self.network_mounts
                    .release_connection_after_session_close(&connection);
            }
            if error_text.is_empty() {
                error_text = "create-failed".to_string();
            }
            return Err(error_text);
        }

        self.network_mounts.insert(target_id, mounted.clone());

        Ok(mounted.mount_result(target_id))
    }

    pub fn remove_disk(&mut self, target_id: u32) -> AppResult<()> {
        // Stop network callbacks before asking AppKernel to join disk workers.
        // The workers can be inside Media::read_bytes/stage_write, so waiting
        // for AkRemoveDisk first would make a disconnected session stall exit.
        let mounted = self.network_mounts.take(target_id);
        if let Some(mounted) = &mounted {
            mounted.shutdown();
        }

        let mut error_text = String::new();
        let media = self
            .context
            .remove_managed_disk_with_media(target_id, Some(&mut error_text));
        let Some(media) = media else {
            if let Some(mounted) = mounted {
                let active_connection = mounted
                    .session
                    .active_connection()
                    .unwrap_or_else(|| Arc::clone(mounted.session.connection()));
                self.network_mounts
                    .release_connection_after_session_close(&active_connection);
            }
            if error_text.is_empty() {
                error_text = "remove-failed".to_string();
            }
            return Err(error_text);
        };
        drop(media);

        if let Some(mounted) = mounted {
            let active_connection = mounted
                .session
                .active_connection()
                .unwrap_or_else(|| Arc::clone(mounted.session.connection()));
            let session_closed = close_session_for_cleanup(&mounted.session);
            if session_closed {
                self.network_mounts
                    .release_connection_after_session_close(&active_connection);
            }
        }
        self.network_mounts.clear_cleanup_mark(target_id);
        self.shared_memory.unbind_target(target_id, false);

        Ok(())
    }

    pub fn remove_targets(&mut self, selector: RemoveTargetSelector) -> AppResult<Vec<u32>> {
        let target_ids = match selector {
            RemoveTargetSelector::All => self
                .context
                .snapshot_managed_disks()
                .into_iter()
                .map(|disk| disk.target_id)
                .collect::<Vec<_>>(),
            RemoveTargetSelector::One(target_id) => vec![target_id],
        };

        for target_id in &target_ids {
            self.remove_disk(*target_id)?;
        }
        Ok(target_ids)
    }

    pub fn remove_shared_memory(
        &mut self,
        selector: RemoveSharedMemorySelector,
    ) -> AppResult<Vec<u64>> {
        match selector {
            RemoveSharedMemorySelector::All => self.shared_memory.remove_all_shared_memory(),
            RemoveSharedMemorySelector::One(smid) => {
                self.shared_memory.remove_shared_memory(smid)?;
                Ok(vec![smid])
            }
        }
    }

    fn remove_all_disks_for_shutdown(&mut self) {
        let target_ids = self
            .context
            .snapshot_managed_disks()
            .into_iter()
            .map(|disk| disk.target_id)
            .collect::<Vec<_>>();

        for target_id in target_ids {
            let mut error_text = String::new();
            let media = self
                .context
                .remove_managed_disk_with_media(target_id, Some(&mut error_text));
            drop(media);
            let _ = self.network_mounts.take(target_id);
            self.network_mounts.clear_cleanup_mark(target_id);
            self.shared_memory.unbind_target(target_id, false);
        }
    }

    pub fn reap_dead_network_disks(&mut self) -> AppResult<Vec<u32>> {
        let removals = self.network_mounts.cleanup_target_ids();

        let mut removed = Vec::new();
        for target_id in &removals {
            self.remove_disk(*target_id)?;
            removed.push(*target_id);
        }
        for target_id in removals {
            self.network_mounts.clear_cleanup_mark(target_id);
        }
        Ok(removed)
    }

    pub fn network_mounts(&self) -> Vec<NetworkMountResult> {
        self.network_mounts.network_mounts()
    }

    pub fn apply_network_data_changed(&mut self) -> AppResult<Vec<u32>> {
        let target_ids = self.network_mounts.take_data_changed_target_ids();
        let mut changed = Vec::new();
        for target_id in target_ids {
            let mut error_text = String::new();
            if !self
                .context
                .notify_managed_disk_data_changed(target_id, Some(&mut error_text))
            {
                if error_text.is_empty() {
                    error_text = "notify-data-changed-failed".to_string();
                }
                return Err(format!(
                    "notify managed disk data changed target={} failed: {}",
                    target_id, error_text
                ));
            }
            changed.push(target_id);
        }
        Ok(changed)
    }

    pub fn poll_managed_disk_response(&mut self) -> AppResult<Option<ManagedDiskResponse>> {
        let response = self.context.poll_managed_disk_response();
        if let Some(response) = response {
            self.handle_host_response(&response)?;
            return Ok(Some(response));
        }
        Ok(None)
    }

    pub fn poll_managed_disk_event(&mut self) -> AppResult<Option<HostManagedDiskEvent>> {
        let event = self.context.poll_managed_disk_event();
        if let Some(event) = event {
            let notice = self.handle_host_disk_event(&event)?;
            return Ok(Some(notice));
        }
        Ok(None)
    }

    pub fn poll_managed_session_notice(&mut self) -> AppResult<Option<ManagedSessionNotice>> {
        let notice = self.context.poll_managed_session_notice();
        if let Some(notice) = notice {
            self.handle_host_session_notice(&notice)?;
            return Ok(Some(notice));
        }
        Ok(None)
    }

    pub fn snapshot_shared_memory(&self) -> Vec<SharedMemorySnapshot> {
        self.shared_memory.snapshots()
    }

    pub fn debug_read_target_bytes(
        &self,
        target_id: u32,
        offset: u64,
        length: usize,
    ) -> AppResult<Vec<u8>> {
        self.shared_memory
            .read_bound_target_bytes(target_id, offset, length)
    }

    pub fn debug_write_target_bytes(
        &self,
        target_id: u32,
        offset: u64,
        data: &[u8],
    ) -> AppResult<()> {
        self.shared_memory
            .write_bound_target_bytes(target_id, offset, data)
    }

    fn handle_host_response(&mut self, response: &ManagedDiskResponse) -> AppResult<()> {
        match response.response_type {
            ManagedDiskResponseType::DiskRemoved => {
                self.shared_memory.unbind_target(response.target_id, false);
                return Ok(());
            }
            ManagedDiskResponseType::WriteFinalCommitted => {}
            _ => return Ok(()),
        }
        let Some((_smid, siblings)) = self.shared_memory.sibling_targets(response.target_id) else {
            return Ok(());
        };
        let mut first_error = None;
        for target_id in siblings {
            let mut error_text = String::new();
            if !self
                .context
                .notify_managed_disk_data_changed(target_id, Some(&mut error_text))
            {
                if error_text.is_empty() {
                    error_text = "notify-data-changed-failed".to_string();
                }
                if first_error.is_none() {
                    first_error = Some(format!(
                        "notify sibling target={} from target={} failed: {}",
                        target_id, response.target_id, error_text
                    ));
                }
            }
        }
        match first_error {
            Some(error) => Err(error),
            None => Ok(()),
        }
    }

    fn handle_host_disk_event(
        &mut self,
        event: &ManagedDiskEvent,
    ) -> AppResult<HostManagedDiskEvent> {
        Ok(HostManagedDiskEvent {
            event: *event,
            preserved_smid: None,
        })
    }

    fn handle_host_session_notice(&mut self, notice: &ManagedSessionNotice) -> AppResult<()> {
        match notice.notice_type {
            ManagedSessionNoticeType::Broken => {
                crate::diagnostics::record_appkernel_session_broken(notice.status);
                Ok(())
            }
        }
    }
}

fn mib_to_bytes(size_mib: u64) -> AppResult<u64> {
    if size_mib == 0 {
        return Err("disk size mib must be > 0".to_string());
    }
    size_mib
        .checked_mul(1024 * 1024)
        .ok_or_else(|| "disk-size-overflow".to_string())
}

fn open_raw_file_media(file_path: &str, force_read_only: bool) -> AppResult<RawFileMedia> {
    let path = PathBuf::from(file_path);
    if !path.is_file() {
        return Err(format!(
            "file path must point to an existing file: {}",
            file_path
        ));
    }

    RawFileMedia::open(&path, force_read_only, DEFAULT_SECTOR_SIZE)
        .map_err(|error| map_raw_file_media_error(error, file_path))
}

fn map_raw_file_media_error(error: RawFileMediaError, file_path: &str) -> String {
    match error {
        RawFileMediaError::OpenFailed {
            read_write,
            read_only,
        } => format!(
            "open raw file failed: {} | read_write={} | read_only={}",
            file_path, read_write, read_only
        ),
        RawFileMediaError::MetadataFailed(io_error) => {
            format!(
                "read raw file metadata failed: {} | {}",
                file_path, io_error
            )
        }
        RawFileMediaError::NoUsableCapacity { actual_size_bytes } => format!(
            "raw file must not be empty: {} | actual_bytes={}",
            file_path, actual_size_bytes
        ),
    }
}

impl MountedNetworkDisk {
    fn new(
        server_url: String,
        disk_id: String,
        remote_backend_id: [u8; 16],
        session: DiskSession,
        disk_size_bytes: u64,
        read_only: bool,
        cache_enabled: bool,
        reconnect_enabled: bool,
    ) -> Self {
        Self {
            server_url,
            disk_id,
            remote_backend_id,
            session,
            disk_size_bytes,
            read_only,
            cache_enabled,
            reconnect_enabled,
        }
    }

    fn shutdown(&self) {
        let _ = self.session.close();
    }

    fn mount_result(&self, target_id: u32) -> NetworkMountResult {
        NetworkMountResult {
            target_id,
            server_url: self.server_url.clone(),
            disk_id: self.disk_id.clone(),
            session_id: self.session.session_id(),
            disk_size_bytes: self.disk_size_bytes,
            read_only: self.read_only,
            cache_enabled: self.cache_enabled,
            reconnect_enabled: self.reconnect_enabled,
        }
    }
}

impl NetworkMountRegistry {
    fn insert(&self, target_id: u32, mounted: MountedNetworkDisk) {
        self.state
            .lock()
            .expect("network_mount_state poisoned")
            .mounted
            .insert(target_id, mounted);
    }

    fn take(&self, target_id: u32) -> Option<MountedNetworkDisk> {
        let mut state = self.state.lock().expect("network_mount_state poisoned");
        state.pending_data_changed_targets.remove(&target_id);
        state.mounted.remove(&target_id)
    }

    fn mark_for_cleanup(&self, target_id: u32) {
        self.state
            .lock()
            .expect("network_mount_state poisoned")
            .pending_cleanup_targets
            .insert(target_id);
    }

    fn mark_session_for_cleanup(&self, server_url: &str, session_id: u64) {
        let target_ids = {
            let state = self.state.lock().expect("network_mount_state poisoned");
            state
                .mounted
                .iter()
                .filter_map(|(target_id, mounted)| {
                    if mounted.server_url == server_url
                        && mounted.session.session_id() == session_id
                    {
                        Some(*target_id)
                    } else {
                        None
                    }
                })
                .collect::<Vec<_>>()
        };

        let mut state = self.state.lock().expect("network_mount_state poisoned");
        for target_id in target_ids {
            state.pending_cleanup_targets.insert(target_id);
        }
    }

    fn mark_connection_for_cleanup(&self, server_url: &str) {
        let target_ids = {
            let state = self.state.lock().expect("network_mount_state poisoned");
            state
                .mounted
                .iter()
                .filter_map(|(target_id, mounted)| {
                    if mounted.server_url == server_url && !mounted.reconnect_enabled {
                        Some(*target_id)
                    } else {
                        None
                    }
                })
                .collect::<Vec<_>>()
        };

        let mut state = self.state.lock().expect("network_mount_state poisoned");
        for target_id in target_ids {
            state.pending_cleanup_targets.insert(target_id);
        }
    }

    fn mark_session_data_changed(&self, server_url: &str, session_id: u64) {
        let target_ids = {
            let state = self.state.lock().expect("network_mount_state poisoned");
            state
                .mounted
                .iter()
                .filter_map(|(target_id, mounted)| {
                    if mounted.server_url == server_url
                        && mounted.session.session_id() == session_id
                    {
                        Some(*target_id)
                    } else {
                        None
                    }
                })
                .collect::<Vec<_>>()
        };

        let mut state = self.state.lock().expect("network_mount_state poisoned");
        for target_id in target_ids {
            state.pending_data_changed_targets.insert(target_id);
        }
    }

    fn acquire_connection(
        &self,
        server_url: &ServerUrl,
    ) -> Result<Arc<GatewayConnection>, NetworkClientError> {
        if let Some(runtime) = self.runtime(server_url.as_str()) {
            if let Some(connection) = runtime.connection() {
                return Ok(connection);
            }
            if runtime.has_auto_reconnect_sessions() {
                return Err(NetworkClientError::SessionUnavailable);
            }
            self.remove_runtime_if_matches(server_url.as_str(), &runtime);
        }
        if let Some(connection) = self.connection(server_url.as_str()) {
            return Ok(connection);
        }

        let connection = GatewayConnection::new(server_url.clone());
        let runtime = GatewayRuntime::new(Arc::clone(&connection));
        self.configure_runtime(&runtime);
        connection.connect()?;
        self.mark_matrix_online(server_url, 1);
        self.insert_runtime(server_url.to_string(), runtime);
        self.insert_connection(server_url.to_string(), Arc::clone(&connection));
        Ok(connection)
    }

    fn register_matrix_session(
        &self,
        target_id: u32,
        server_url: &ServerUrl,
        reconnect_enabled: bool,
    ) -> Result<(), String> {
        let mut state = self.state.lock().expect("network_mount_state poisoned");
        state
            .matrix
            .register_session(
                LogicalSessionId::new(u64::from(target_id)),
                EndpointKey::new(server_url),
                if reconnect_enabled {
                    ReconnectPolicy::Auto
                } else {
                    ReconnectPolicy::Disabled
                },
            )
            .map(|_| ())
            .map_err(|error| format!("matrix session registration failed: {error:?}"))
    }

    fn mark_matrix_online(&self, server_url: &ServerUrl, generation: u64) {
        let mut state = self.state.lock().expect("network_mount_state poisoned");
        let key = EndpointKey::new(server_url);
        let _ = state.matrix.apply(MatrixEvent::ConnectionOnline {
            endpoint: key,
            generation: network_core::client::ConnectionGeneration::new(generation),
        });
    }

    fn configure_runtime(&self, runtime: &GatewayRuntime) {
        let notice_registry = self.clone();
        let notice_server_url = runtime.server_url().to_string();
        runtime.set_session_notice_handler(Some(Arc::new(move |notice: SessionCloseNotice| {
            if notice.reason_code != SESSION_CLOSE_REASON_NORMAL_CLOSE {
                crate::diagnostics::record_remote_session_close(notice.reason_code);
            }
            notice_registry.mark_session_for_cleanup(&notice_server_url, notice.session_id);
        })));
        let data_changed_registry = self.clone();
        let data_changed_server_url = runtime.server_url().to_string();
        runtime.set_session_data_changed_handler(Some(Arc::new(
            move |notice: SessionDataChangedNotice| {
                data_changed_registry
                    .mark_session_data_changed(&data_changed_server_url, notice.session_id);
            },
        )));
        let disconnect_registry = self.clone();
        let disconnect_server_url = runtime.server_url().to_string();
        runtime.set_disconnect_handler(Some(Arc::new(move || {
            disconnect_registry.mark_connection_for_cleanup(&disconnect_server_url);
        })));
        runtime.set_disconnect_observer(Some(Arc::new(
            crate::diagnostics::record_network_disconnect,
        )));
    }

    fn runtime_for_connection(
        &self,
        server_url: &str,
        connection: &Arc<GatewayConnection>,
    ) -> Option<GatewayRuntime> {
        let state = self.state.lock().expect("network_mount_state poisoned");
        state.runtimes.get(server_url).and_then(|runtime| {
            runtime
                .connection()
                .filter(|current| Arc::ptr_eq(current, connection))?;
            Some(runtime.clone())
        })
    }

    fn insert_runtime(&self, server_url: String, runtime: GatewayRuntime) {
        self.state
            .lock()
            .expect("network_mount_state poisoned")
            .runtimes
            .insert(server_url, runtime);
    }

    fn runtime(&self, server_url: &str) -> Option<GatewayRuntime> {
        self.state
            .lock()
            .expect("network_mount_state poisoned")
            .runtimes
            .get(server_url)
            .cloned()
    }

    fn connection(&self, server_url: &str) -> Option<Arc<GatewayConnection>> {
        let mut state = self.state.lock().expect("network_mount_state poisoned");
        if let Some(connection) = state.connections.get(server_url) {
            if connection.is_connected() {
                return Some(Arc::clone(connection));
            }
        }
        state.connections.remove(server_url);
        None
    }

    fn insert_connection(&self, server_url: String, connection: Arc<GatewayConnection>) {
        self.state
            .lock()
            .expect("network_mount_state poisoned")
            .connections
            .insert(server_url, connection);
    }

    fn release_connection_after_session_close(&self, connection: &Arc<GatewayConnection>) {
        let server_url = connection.server_url().as_str();
        if let Some(runtime) = self.runtime(server_url) {
            if let Some(current) = runtime.connection() {
                if current.should_close_after_session_close() {
                    let _ = current.close();
                    self.remove_runtime_if_matches(server_url, &runtime);
                }
            } else if !runtime.has_auto_reconnect_sessions() {
                self.remove_runtime_if_matches(server_url, &runtime);
            }
            return;
        }
        if connection.should_close_after_session_close() {
            let _ = connection.close();
            self.remove_connection_if_matches(server_url, connection);
            return;
        }
        if !connection.is_connected() {
            self.remove_connection_if_matches(server_url, connection);
        }
    }

    fn remove_connection_if_matches(&self, server_url: &str, connection: &Arc<GatewayConnection>) {
        let mut state = self.state.lock().expect("network_mount_state poisoned");
        let should_remove = state
            .connections
            .get(server_url)
            .map(|current| Arc::ptr_eq(current, connection))
            .unwrap_or(false);
        if should_remove {
            state.connections.remove(server_url);
        }
    }

    fn remove_runtime_if_matches(&self, server_url: &str, runtime: &GatewayRuntime) {
        let mut state = self.state.lock().expect("network_mount_state poisoned");
        let should_remove = state
            .runtimes
            .get(server_url)
            .map(|current| current.same_instance(runtime))
            .unwrap_or(false);
        if should_remove {
            state.runtimes.remove(server_url);
            state.connections.remove(server_url);
        }
    }

    fn clear_cleanup_mark(&self, target_id: u32) {
        self.state
            .lock()
            .expect("network_mount_state poisoned")
            .pending_cleanup_targets
            .remove(&target_id);
    }

    fn take_data_changed_target_ids(&self) -> Vec<u32> {
        let mut state = self.state.lock().expect("network_mount_state poisoned");
        let target_ids = state
            .pending_data_changed_targets
            .iter()
            .copied()
            .filter(|target_id| state.mounted.contains_key(target_id))
            .collect::<Vec<_>>();
        for target_id in &target_ids {
            state.pending_data_changed_targets.remove(target_id);
        }
        target_ids
    }

    fn ensure_unique_mount(
        &self,
        server_url: &str,
        disk_id: &str,
        remote_backend_id: [u8; 16],
    ) -> AppResult<()> {
        let state = self.state.lock().expect("network_mount_state poisoned");
        for mounted in state.mounted.values() {
            if mounted.server_url != server_url {
                continue;
            }
            if mounted.disk_id == disk_id {
                return Err("duplicate remote disk".to_string());
            }
            if mounted.remote_backend_id == remote_backend_id {
                return Err("duplicate remote backend".to_string());
            }
        }
        Ok(())
    }

    fn cleanup_marker(&self, target_id: u32) -> Arc<dyn Fn() + Send + Sync> {
        let registry = self.clone();
        Arc::new(move || {
            registry.mark_for_cleanup(target_id);
        })
    }

    fn cleanup_target_ids(&self) -> Vec<u32> {
        let state = self.state.lock().expect("network_mount_state poisoned");
        collect_cleanup_target_ids(&state.mounted, &state.pending_cleanup_targets)
    }

    fn network_mounts(&self) -> Vec<NetworkMountResult> {
        self.state
            .lock()
            .expect("network_mount_state poisoned")
            .mounted
            .iter()
            .map(|(target_id, mounted)| mounted.mount_result(*target_id))
            .collect()
    }

    fn set_runtime_config(&self, config: NetworkRuntimeConfig) {
        let sessions = self
            .state
            .lock()
            .expect("network_mount_state poisoned")
            .mounted
            .values()
            .map(|mounted| mounted.session.clone())
            .collect::<Vec<_>>();
        for session in sessions {
            session.set_runtime_config(config);
        }
    }

    fn close_sessions(&self) {
        let sessions = self
            .state
            .lock()
            .expect("network_mount_state poisoned")
            .mounted
            .values()
            .map(|mounted| mounted.session.clone())
            .collect::<Vec<_>>();

        // Do not hold the registry lock while closing a session.  A close can
        // send a notice and trigger a connection callback that consults this
        // registry again.
        for session in sessions {
            let _ = session.close();
        }
    }

    fn clear(&self) {
        let mut state = self.state.lock().expect("network_mount_state poisoned");
        let runtimes = state.runtimes.values().cloned().collect::<Vec<_>>();
        state.connections.clear();
        state.runtimes.clear();
        state.mounted.clear();
        state.pending_cleanup_targets.clear();
        state.pending_data_changed_targets.clear();
        drop(state);
        for runtime in runtimes {
            runtime.close();
        }
    }

    fn try_diagnostic_snapshot(&self) -> Option<NetworkMountDiagnosticSnapshot> {
        let state = match self.state.try_lock() {
            Ok(state) => state,
            Err(TryLockError::WouldBlock) => return None,
            Err(TryLockError::Poisoned(error)) => error.into_inner(),
        };
        let sessions = state
            .mounted
            .values()
            .map(|mounted| mounted.session.clone())
            .collect::<Vec<_>>();
        let mut snapshot = NetworkMountDiagnosticSnapshot {
            connection_count: saturating_u32(state.runtimes.len().max(state.connections.len())),
            connected_connection_count: saturating_u32(
                state
                    .runtimes
                    .values()
                    .filter_map(|runtime| runtime.connection())
                    .count()
                    + state
                        .connections
                        .iter()
                        .filter(|(server_url, _)| !state.runtimes.contains_key(*server_url))
                        .filter(|(_, connection)| connection.is_connected())
                        .count(),
            ),
            mounted_disk_count: saturating_u32(state.mounted.len()),
            cached_disk_count: saturating_u32(
                state
                    .mounted
                    .values()
                    .filter(|mounted| mounted.cache_enabled)
                    .count(),
            ),
            terminal_session_count: 0,
            pending_cleanup_count: saturating_u32(state.pending_cleanup_targets.len()),
            pending_data_changed_count: saturating_u32(state.pending_data_changed_targets.len()),
        };
        drop(state);
        snapshot.terminal_session_count = saturating_u32(
            sessions
                .iter()
                .filter(|session| session.try_diagnostic_snapshot().terminal)
                .count(),
        );
        Some(snapshot)
    }
}

fn saturating_u32(value: usize) -> u32 {
    u32::try_from(value).unwrap_or(u32::MAX)
}

fn collect_cleanup_target_ids(
    mounted_network_disks: &BTreeMap<u32, MountedNetworkDisk>,
    pending_cleanup_targets: &BTreeSet<u32>,
) -> Vec<u32> {
    mounted_network_disks
        .iter()
        .filter_map(|(target_id, mounted)| {
            if pending_cleanup_targets.contains(target_id)
                || mounted.session.is_terminal()
                || (!mounted.reconnect_enabled && !mounted.session.is_connection_alive())
            {
                Some(*target_id)
            } else {
                None
            }
        })
        .collect()
}

fn close_session_for_cleanup(session: &DiskSession) -> bool {
    match session.close() {
        Ok(()) | Err(NetworkClientError::SessionUnavailable) => true,
        Err(_) => false,
    }
}

#[cfg(test)]
mod tests {
    use super::MountedNetworkDisk;
    use super::NetworkMountRegistry;
    use super::NetworkMountResult;
    use super::close_session_for_cleanup;
    use super::collect_cleanup_target_ids;
    use network_core::client::DiskSession;
    use network_core::client::GatewayConnection;
    use network_core::config::NetworkRuntimeConfig;
    use network_core::config::NetworkRuntimeConfigHandle;
    use network_core::config::ServerUrl;
    use network_core::test_support::clear_session;
    use network_core::test_support::expect_client_hello;
    use network_core::test_support::is_session_active;
    use network_core::test_support::stage_connection;
    use std::collections::BTreeMap;
    use std::collections::BTreeSet;
    use std::net::TcpListener;
    use std::sync::Arc;
    use std::thread;
    use std::time::Duration;

    struct ConnectedMountHarness {
        mounted: MountedNetworkDisk,
        connection: Arc<GatewayConnection>,
        server: thread::JoinHandle<()>,
    }

    impl ConnectedMountHarness {
        fn shutdown(self) {
            let _ = self.connection.close();
            let _ = self.server.join();
        }
    }

    fn default_runtime_config_handle() -> NetworkRuntimeConfigHandle {
        NetworkRuntimeConfigHandle::default()
    }

    fn connected_mount(_target_id: u32, disk_id: &str, session_id: u64) -> ConnectedMountHarness {
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
        let address = listener.local_addr().expect("local addr should succeed");
        let server = thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("accept should succeed");
            expect_client_hello(&mut stream);
            thread::sleep(Duration::from_millis(200));
        });

        let connection = stage_connection(&format!("zydn://{address}"), session_id);
        connection.connect().expect("connect should succeed");
        let session = DiskSession::new(
            connection.clone(),
            session_id,
            default_runtime_config_handle(),
        )
        .expect("session should build");
        ConnectedMountHarness {
            mounted: MountedNetworkDisk {
                server_url: connection.server_url().to_string(),
                disk_id: disk_id.to_string(),
                remote_backend_id: [0u8; 16],
                session,
                disk_size_bytes: 4096,
                read_only: false,
                cache_enabled: false,
                reconnect_enabled: false,
            },
            connection,
            server,
        }
    }

    #[test]
    fn collect_cleanup_target_ids_includes_explicit_pending_targets() {
        let mount = connected_mount(3, "A1b2C3d4E5f6G7h8", 77);
        let mounted_network_disks = BTreeMap::from([(3, mount.mounted.clone())]);
        let pending_cleanup_targets = BTreeSet::from([3]);

        assert_eq!(
            collect_cleanup_target_ids(&mounted_network_disks, &pending_cleanup_targets),
            vec![3]
        );

        mount.shutdown();
    }

    #[test]
    fn collect_cleanup_target_ids_includes_connection_loss() {
        let connection = stage_connection("zydn://127.0.0.1:1", 77);
        let session = DiskSession::new(connection, 77, default_runtime_config_handle())
            .expect("session should build");
        let mounted_network_disks = BTreeMap::from([(
            4,
            MountedNetworkDisk {
                server_url: "zydn://127.0.0.1:1".to_string(),
                disk_id: "A1b2C3d4E5f6G7h8".to_string(),
                remote_backend_id: [0u8; 16],
                session,
                disk_size_bytes: 4096,
                read_only: false,
                cache_enabled: false,
                reconnect_enabled: false,
            },
        )]);

        assert_eq!(
            collect_cleanup_target_ids(&mounted_network_disks, &BTreeSet::new()),
            vec![4]
        );
    }

    #[test]
    fn collect_cleanup_target_ids_keeps_reconnecting_sessions_during_connection_loss() {
        let connection = stage_connection("zydn://127.0.0.1:1", 77);
        let session = DiskSession::new(connection, 77, default_runtime_config_handle())
            .expect("session should build");
        let mounted_network_disks = BTreeMap::from([(
            4,
            MountedNetworkDisk {
                server_url: "zydn://127.0.0.1:1".to_string(),
                disk_id: "A1b2C3d4E5f6G7h8".to_string(),
                remote_backend_id: [0u8; 16],
                session,
                disk_size_bytes: 4096,
                read_only: false,
                cache_enabled: false,
                reconnect_enabled: true,
            },
        )]);

        assert!(collect_cleanup_target_ids(&mounted_network_disks, &BTreeSet::new()).is_empty());
    }

    #[test]
    fn collect_cleanup_target_ids_includes_terminal_sessions() {
        let mount = connected_mount(5, "A1b2C3d4E5f6G7h8", 88);
        clear_session(&mount.connection, 88);
        let _ = mount
            .mounted
            .session
            .ensure_usable()
            .expect_err("cleared session should fail");
        let mounted_network_disks = BTreeMap::from([(5, mount.mounted.clone())]);

        assert_eq!(
            collect_cleanup_target_ids(&mounted_network_disks, &BTreeSet::new()),
            vec![5]
        );

        mount.shutdown();
    }

    #[test]
    fn network_mount_registry_updates_runtime_config_for_live_sessions() {
        let mount = connected_mount(9, "A1b2C3d4E5f6G7h8", 102);
        let registry = NetworkMountRegistry::default();
        registry.insert(9, mount.mounted.clone());

        registry.set_runtime_config(NetworkRuntimeConfig {
            compression_enabled: true,
        });

        assert_eq!(
            mount.mounted.session.runtime_config(),
            NetworkRuntimeConfig {
                compression_enabled: true,
            }
        );

        mount.shutdown();
    }

    #[test]
    fn network_mount_registry_tracks_mounts_and_cleanup_marks() {
        let mount = connected_mount(6, "A1b2C3d4E5f6G7h8", 99);
        let registry = NetworkMountRegistry::default();
        registry.insert(6, mount.mounted.clone());

        assert_eq!(
            registry.network_mounts(),
            vec![NetworkMountResult {
                target_id: 6,
                server_url: mount.mounted.server_url.clone(),
                disk_id: mount.mounted.disk_id.clone(),
                session_id: 99,
                disk_size_bytes: 4096,
                read_only: false,
                cache_enabled: false,
                reconnect_enabled: false,
            }]
        );

        registry.mark_for_cleanup(6);
        assert_eq!(registry.cleanup_target_ids(), vec![6]);

        let taken = registry.take(6).expect("mount should exist");
        assert_eq!(taken.session.session_id(), 99);
        registry.clear_cleanup_mark(6);
        assert!(registry.network_mounts().is_empty());

        mount.shutdown();
    }

    #[test]
    fn network_mount_registry_reuses_one_runtime_connection() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind should succeed");
        let address = listener
            .local_addr()
            .expect("local address should be available");
        let server = thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("accept should succeed");
            expect_client_hello(&mut stream);
            thread::sleep(Duration::from_millis(100));
        });

        let registry = NetworkMountRegistry::default();
        let server_url =
            ServerUrl::parse(&format!("zydn://{address}")).expect("server URL should parse");
        let first = registry
            .acquire_connection(&server_url)
            .expect("first connection should succeed");
        let second = registry
            .acquire_connection(&server_url)
            .expect("second connection should reuse the runtime");
        assert!(Arc::ptr_eq(&first, &second));

        registry.clear();
        server.join().expect("server should join");
    }

    #[test]
    fn network_mount_registry_rejects_duplicate_remote_disk_and_backend() {
        let mount = connected_mount(7, "A1b2C3d4E5f6G7h8", 100);
        let registry = NetworkMountRegistry::default();
        registry.insert(7, mount.mounted.clone());

        let duplicate_disk = registry
            .ensure_unique_mount(&mount.mounted.server_url, &mount.mounted.disk_id, [1u8; 16])
            .expect_err("duplicate disk should fail");
        assert_eq!(duplicate_disk, "duplicate remote disk");

        let duplicate_backend = registry
            .ensure_unique_mount(&mount.mounted.server_url, "B1b2C3d4E5f6G7h8", [0u8; 16])
            .expect_err("duplicate backend should fail");
        assert_eq!(duplicate_backend, "duplicate remote backend");

        let other_server =
            registry.ensure_unique_mount("zydn://127.0.0.1:2", &mount.mounted.disk_id, [0u8; 16]);
        assert!(other_server.is_ok());

        mount.shutdown();
    }

    #[test]
    fn network_mount_registry_tracks_pending_data_changed_targets() {
        let mount = connected_mount(8, "A1b2C3d4E5f6G7h8", 101);
        let registry = NetworkMountRegistry::default();
        registry.insert(8, mount.mounted.clone());

        registry.mark_session_data_changed(&mount.mounted.server_url, 101);
        assert_eq!(registry.take_data_changed_target_ids(), vec![8]);
        assert!(registry.take_data_changed_target_ids().is_empty());

        mount.shutdown();
    }

    #[test]
    fn network_mount_registry_closes_sessions_before_backend_shutdown() {
        let mount = connected_mount(11, "A1b2C3d4E5f6G7h8", 123);
        let registry = NetworkMountRegistry::default();
        registry.insert(11, mount.mounted.clone());

        registry.close_sessions();

        assert!(mount.mounted.session.is_closed());
        assert!(!is_session_active(&mount.connection, 123));

        registry.clear();
        mount.server.join().expect("server should join");
    }

    #[test]
    fn network_mount_registry_releases_connection_by_canonical_server_url() {
        let mount = connected_mount(10, "A1b2C3d4E5f6G7h8", 122);
        let registry = NetworkMountRegistry::default();
        let server_url = mount.connection.server_url().to_string();
        registry.insert_connection(server_url.clone(), Arc::clone(&mount.connection));

        assert!(
            registry
                .state
                .lock()
                .expect("network mount state should not be poisoned")
                .connections
                .contains_key(&server_url)
        );

        clear_session(&mount.connection, 122);
        registry.release_connection_after_session_close(&mount.connection);

        assert!(
            registry
                .state
                .lock()
                .expect("network mount state should not be poisoned")
                .connections
                .is_empty()
        );

        mount.shutdown();
    }

    #[test]
    fn close_session_for_cleanup_marks_cleared_session_as_closed() {
        let connection = stage_connection("zydn://127.0.0.1:1", 123);
        let session = DiskSession::new(connection.clone(), 123, default_runtime_config_handle())
            .expect("session should build");

        clear_session(&connection, 123);

        assert!(close_session_for_cleanup(&session));
        assert!(session.is_closed());
        assert!(!is_session_active(&connection, 123));
    }
}
