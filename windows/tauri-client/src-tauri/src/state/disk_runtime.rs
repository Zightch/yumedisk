use backend_rust::Media;
use std::sync::Arc;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum MemoryMediaKind {
    DenseMem,
    SparseMem,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum DiskRuntimeStatus {
    Unmounted,
    Mounted {
        device_id: u32,
    },
    /// 系统弹出后，目标已经释放，但介质（网络盘 cache/队列）里还有数据没提交。
    /// 只有网络盘会进入这个状态；挂载、编辑、删除在同步完成或用户停止之前都不可用。
    Syncing,
    Invalid {
        reason: String,
    },
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum DiskMediaConfig {
    Memory {
        memory_kind: MemoryMediaKind,
        capacity_bytes: u64,
    },
    File {
        file_path: String,
        capacity_bytes: u64,
    },
    Network {
        server_url: String,
        remote_disk_id: String,
        auth_material: String,
        capacity_bytes: u64,
        cache_enabled: bool,
        compression_enabled: bool,
    },
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DiskRuntimeSnapshot {
    pub local_disk_id: String,
    pub disk_name: String,
    pub auto_mount: bool,
    pub configured_read_only: bool,
    pub source_read_only: bool,
    pub status: DiskRuntimeStatus,
    pub media: DiskMediaConfig,
}

pub struct RemovedDiskRuntime {
    pub(crate) index: usize,
    pub(crate) runtime: DiskRuntime,
}

pub struct DiskRuntimeStore {
    next_disk_number: u64,
    runtimes: Vec<DiskRuntime>,
    pub(super) pending_deletions: Vec<super::disk_catalog::PendingDiskDeletion>,
}

pub struct DiskRuntime {
    local_disk_id: String,
    disk_name: String,
    auto_mount: bool,
    configured_read_only: bool,
    source_read_only: bool,
    state: DiskRuntimeStatus,
    adoption_pending: bool,
    profile_update: Option<Arc<std::sync::Mutex<()>>>,
    media_config: DiskMediaConfig,
    media: Option<Arc<dyn Media>>,
}

impl Default for DiskRuntimeStore {
    fn default() -> Self {
        Self {
            next_disk_number: 1,
            runtimes: Vec::new(),
            pending_deletions: Vec::new(),
        }
    }
}

impl DiskRuntimeStore {
    pub fn allocate_local_disk_id(&mut self) -> String {
        let local_disk_id = format!("disk-{}", self.next_disk_number);
        self.next_disk_number += 1;
        local_disk_id
    }

    pub fn insert_runtime(&mut self, runtime: DiskRuntime) {
        self.bump_next_disk_number_from_local_disk_id(runtime.local_disk_id());
        self.runtimes.push(runtime);
    }

    pub fn restore_removed_runtime(&mut self, removed: RemovedDiskRuntime) {
        self.bump_next_disk_number_from_local_disk_id(removed.runtime.local_disk_id());
        let index = removed.index.min(self.runtimes.len());
        self.runtimes.insert(index, removed.runtime);
    }

    pub fn snapshots(&self) -> Vec<DiskRuntimeSnapshot> {
        self.runtimes.iter().map(DiskRuntime::snapshot).collect()
    }

    pub fn find_runtime_mut(&mut self, local_disk_id: &str) -> Option<&mut DiskRuntime> {
        self.runtimes
            .iter_mut()
            .find(|runtime| runtime.local_disk_id() == local_disk_id)
    }

    pub fn find_runtime(&self, local_disk_id: &str) -> Option<&DiskRuntime> {
        self.runtimes
            .iter()
            .find(|runtime| runtime.local_disk_id() == local_disk_id)
    }

    pub fn find_runtime_mut_by_device_id(&mut self, device_id: u32) -> Option<&mut DiskRuntime> {
        self.runtimes
            .iter_mut()
            .find(|runtime| runtime.mounted_device_id() == Some(device_id))
    }

    pub fn reserved_disks(&self) -> impl Iterator<Item = &DiskRuntime> {
        self.runtimes.iter().chain(
            self.pending_deletions
                .iter()
                .map(|entry| &entry.removed_runtime.runtime),
        )
    }

    pub fn runtimes_mut(&mut self) -> std::slice::IterMut<'_, DiskRuntime> {
        self.runtimes.iter_mut()
    }

    pub fn runtimes(&self) -> std::slice::Iter<'_, DiskRuntime> {
        self.runtimes.iter()
    }

    pub fn remove_runtime(&mut self, local_disk_id: &str) -> Option<RemovedDiskRuntime> {
        let index = self
            .runtimes
            .iter()
            .position(|runtime| runtime.local_disk_id() == local_disk_id)?;
        Some(RemovedDiskRuntime {
            index,
            runtime: self.runtimes.remove(index),
        })
    }

    fn bump_next_disk_number_from_local_disk_id(&mut self, local_disk_id: &str) {
        let Some(number_text) = local_disk_id.strip_prefix("disk-") else {
            return;
        };

        let Ok(number) = number_text.parse::<u64>() else {
            return;
        };

        if number >= self.next_disk_number {
            self.next_disk_number = number + 1;
        }
    }
}

impl DiskRuntime {
    pub fn new_memory(
        local_disk_id: String,
        disk_name: String,
        auto_mount: bool,
        configured_read_only: bool,
        memory_kind: MemoryMediaKind,
        capacity_bytes: u64,
        media: Arc<dyn Media>,
    ) -> Self {
        Self {
            local_disk_id,
            disk_name,
            auto_mount,
            configured_read_only,
            source_read_only: false,
            adoption_pending: false,
            profile_update: None,
            state: DiskRuntimeStatus::Unmounted,
            media_config: DiskMediaConfig::Memory {
                memory_kind,
                capacity_bytes,
            },
            media: Some(media),
        }
    }

    #[allow(clippy::too_many_arguments)]
    pub fn new_file(
        local_disk_id: String,
        disk_name: String,
        auto_mount: bool,
        configured_read_only: bool,
        file_path: String,
        capacity_bytes: u64,
        source_read_only: bool,
        status: DiskRuntimeStatus,
        media: Option<Arc<dyn Media>>,
    ) -> Self {
        let status = match status {
            DiskRuntimeStatus::Invalid { .. } => DiskRuntimeStatus::Unmounted,
            status => status,
        };
        Self {
            local_disk_id,
            disk_name,
            auto_mount,
            configured_read_only,
            source_read_only,
            adoption_pending: false,
            profile_update: None,
            state: status,
            media_config: DiskMediaConfig::File {
                file_path,
                capacity_bytes,
            },
            media,
        }
    }

    #[allow(clippy::too_many_arguments)]
    pub fn new_network(
        local_disk_id: String,
        disk_name: String,
        auto_mount: bool,
        server_url: String,
        remote_disk_id: String,
        auth_material: String,
        capacity_bytes: u64,
        cache_enabled: bool,
        compression_enabled: bool,
        configured_read_only: bool,
        source_read_only: bool,
    ) -> Self {
        Self {
            local_disk_id,
            disk_name,
            auto_mount,
            configured_read_only,
            source_read_only,
            adoption_pending: false,
            profile_update: Some(Default::default()),
            state: DiskRuntimeStatus::Invalid {
                reason: "网络盘会话未打开".to_string(),
            },
            media_config: DiskMediaConfig::Network {
                server_url,
                remote_disk_id,
                auth_material,
                capacity_bytes,
                cache_enabled: normalize_network_cache_enabled(
                    cache_enabled,
                    configured_read_only,
                    source_read_only,
                ),
                compression_enabled,
            },
            media: None,
        }
    }

    pub fn local_disk_id(&self) -> &str {
        &self.local_disk_id
    }

    pub fn disk_name(&self) -> &str {
        &self.disk_name
    }

    pub fn auto_mount(&self) -> bool {
        self.auto_mount
    }

    pub fn set_user_config(
        &mut self,
        disk_name: String,
        auto_mount: bool,
        configured_read_only: bool,
    ) {
        self.disk_name = disk_name;
        self.auto_mount = auto_mount;
        self.configured_read_only = configured_read_only;
        if let DiskMediaConfig::Network { cache_enabled, .. } = &mut self.media_config {
            *cache_enabled = normalize_network_cache_enabled(
                *cache_enabled,
                self.configured_read_only,
                self.source_read_only,
            );
        }
    }

    pub fn configured_read_only(&self) -> bool {
        self.configured_read_only
    }

    pub fn network_cache_enabled(&self) -> Option<bool> {
        match &self.media_config {
            DiskMediaConfig::Network { cache_enabled, .. } => Some(*cache_enabled),
            DiskMediaConfig::Memory { .. } | DiskMediaConfig::File { .. } => None,
        }
    }

    pub fn network_compression_enabled(&self) -> Option<bool> {
        match &self.media_config {
            DiskMediaConfig::Network {
                compression_enabled,
                ..
            } => Some(*compression_enabled),
            DiskMediaConfig::Memory { .. } | DiskMediaConfig::File { .. } => None,
        }
    }

    pub fn set_network_options(&mut self, cache_enabled: bool, compression_enabled: bool) {
        if let DiskMediaConfig::Network {
            cache_enabled: current_cache_enabled,
            compression_enabled: current_compression_enabled,
            ..
        } = &mut self.media_config
        {
            *current_cache_enabled = normalize_network_cache_enabled(
                cache_enabled,
                self.configured_read_only,
                self.source_read_only,
            );
            *current_compression_enabled = compression_enabled;
        }
    }

    pub fn source_read_only(&self) -> bool {
        self.source_read_only
    }

    pub fn capacity_bytes(&self) -> u64 {
        match &self.media_config {
            DiskMediaConfig::Memory { capacity_bytes, .. } => *capacity_bytes,
            DiskMediaConfig::File { capacity_bytes, .. } => *capacity_bytes,
            DiskMediaConfig::Network { capacity_bytes, .. } => *capacity_bytes,
        }
    }

    pub fn status(&self) -> &DiskRuntimeStatus {
        &self.state
    }

    pub fn mounted_device_id(&self) -> Option<u32> {
        match self.status() {
            DiskRuntimeStatus::Mounted { device_id } => Some(*device_id),
            DiskRuntimeStatus::Unmounted
            | DiskRuntimeStatus::Syncing
            | DiskRuntimeStatus::Invalid { .. } => None,
        }
    }

    pub fn is_syncing(&self) -> bool {
        matches!(self.status(), DiskRuntimeStatus::Syncing)
    }

    pub fn invalid_reason(&self) -> Option<&str> {
        match self.status() {
            DiskRuntimeStatus::Invalid { reason } => Some(reason.as_str()),
            DiskRuntimeStatus::Unmounted
            | DiskRuntimeStatus::Mounted { .. }
            | DiskRuntimeStatus::Syncing => None,
        }
    }

    pub fn is_memory(&self) -> bool {
        matches!(self.media_config, DiskMediaConfig::Memory { .. })
    }

    pub fn is_file(&self) -> bool {
        matches!(self.media_config, DiskMediaConfig::File { .. })
    }

    pub fn is_network(&self) -> bool {
        matches!(self.media_config, DiskMediaConfig::Network { .. })
    }

    pub fn file_path(&self) -> Option<&str> {
        match &self.media_config {
            DiskMediaConfig::Memory { .. } => None,
            DiskMediaConfig::File { file_path, .. } => Some(file_path.as_str()),
            DiskMediaConfig::Network { .. } => None,
        }
    }

    pub fn server_url(&self) -> Option<&str> {
        match &self.media_config {
            DiskMediaConfig::Network { server_url, .. } => Some(server_url.as_str()),
            DiskMediaConfig::Memory { .. } | DiskMediaConfig::File { .. } => None,
        }
    }

    pub fn remote_disk_id(&self) -> Option<&str> {
        match &self.media_config {
            DiskMediaConfig::Network { remote_disk_id, .. } => Some(remote_disk_id.as_str()),
            DiskMediaConfig::Memory { .. } | DiskMediaConfig::File { .. } => None,
        }
    }

    pub fn auth_material(&self) -> Option<&str> {
        match &self.media_config {
            DiskMediaConfig::Network { auth_material, .. } => Some(auth_material.as_str()),
            DiskMediaConfig::Memory { .. } | DiskMediaConfig::File { .. } => None,
        }
    }

    pub fn media_snapshot(&self) -> DiskMediaConfig {
        self.media_config.clone()
    }

    pub fn profile_update(&self) -> Option<Arc<std::sync::Mutex<()>>> {
        self.profile_update.clone()
    }

    pub fn held_media(&self) -> Option<&Arc<dyn Media>> {
        self.media.as_ref()
    }

    pub fn adoption_pending(&self) -> bool {
        self.adoption_pending
    }
    pub fn defer_adoption(&mut self) {
        self.adoption_pending = true;
    }

    fn needs_sync(media: &dyn Media) -> bool {
        media.cache_busy() || media.adopted_count() != 0
    }

    pub fn retain_removed_media(&mut self, media: Arc<dyn Media>) -> bool {
        if self.is_memory() {
            self.media = Some(media);
            self.set_unmounted();
        } else if self.is_network() && Self::needs_sync(media.as_ref()) {
            self.media = Some(media);
            self.set_syncing();
        } else {
            return false;
        }
        true
    }

    pub fn stop_sync(&mut self) {
        if let Some(media) = self.take_media() {
            media.discard_pending();
        }
        self.set_unmounted();
    }

    pub fn complete_sync_if_idle(&mut self) -> bool {
        if !self.is_syncing()
            || self
                .media
                .as_ref()
                .is_some_and(|m| Self::needs_sync(m.as_ref()))
        {
            return false;
        }
        self.media = None;
        self.set_unmounted();
        true
    }

    pub fn take_media(&mut self) -> Option<Arc<dyn Media>> {
        self.media.take()
    }

    pub fn restore_media(&mut self, media: Arc<dyn Media>) {
        self.media = Some(media);
    }

    pub fn set_mounted(&mut self, device_id: u32) {
        self.adoption_pending = false;
        self.state = DiskRuntimeStatus::Mounted { device_id };
    }

    pub fn set_unmounted(&mut self) {
        self.adoption_pending = false;
        self.state = DiskRuntimeStatus::Unmounted;
    }

    /// 系统弹出后还有未提交数据：目标已释放，媒体实例留在 runtime 上继续提交。
    pub fn set_syncing(&mut self) {
        self.adoption_pending = false;
        self.state = DiskRuntimeStatus::Syncing;
    }

    /// 数据状态无法继续信任：保留原因，介质一并丢弃。
    pub fn set_invalid(&mut self, reason: String) {
        self.adoption_pending = false;
        self.state = DiskRuntimeStatus::Invalid { reason };
        self.media = None;
    }

    pub fn set_file_unmounted(&mut self, capacity_bytes: u64, source_read_only: bool) {
        if let DiskMediaConfig::File {
            capacity_bytes: current_capacity_bytes,
            ..
        } = &mut self.media_config
        {
            *current_capacity_bytes = capacity_bytes;
        }
        self.source_read_only = source_read_only;
        self.set_unmounted();
    }

    pub fn set_network_unmounted(&mut self, capacity_bytes: u64, source_read_only: bool) {
        self.refresh_network_metadata(capacity_bytes, source_read_only);
        self.set_unmounted();
    }

    pub fn refresh_network_metadata(&mut self, capacity_bytes: u64, source_read_only: bool) {
        if let DiskMediaConfig::Network {
            capacity_bytes: current_capacity_bytes,
            cache_enabled,
            ..
        } = &mut self.media_config
        {
            *current_capacity_bytes = capacity_bytes;
            *cache_enabled = normalize_network_cache_enabled(
                *cache_enabled,
                self.configured_read_only,
                source_read_only,
            );
        }
        self.source_read_only = source_read_only;
    }

    pub fn network_key(&self) -> Option<(String, String)> {
        match &self.media_config {
            DiskMediaConfig::Network {
                server_url,
                remote_disk_id,
                ..
            } => Some((server_url.clone(), remote_disk_id.clone())),
            DiskMediaConfig::Memory { .. } | DiskMediaConfig::File { .. } => None,
        }
    }

    pub fn snapshot(&self) -> DiskRuntimeSnapshot {
        DiskRuntimeSnapshot {
            local_disk_id: self.local_disk_id().to_string(),
            disk_name: self.disk_name().to_string(),
            auto_mount: self.auto_mount(),
            configured_read_only: self.configured_read_only(),
            source_read_only: self.source_read_only(),
            status: self.status().clone(),
            media: self.media_snapshot(),
        }
    }
}

fn normalize_network_cache_enabled(
    cache_enabled: bool,
    configured_read_only: bool,
    source_read_only: bool,
) -> bool {
    if configured_read_only || source_read_only {
        return false;
    }
    cache_enabled
}

#[cfg(test)]
mod tests {
    use super::DiskRuntime;

    #[test]
    fn new_network_forces_cache_off_when_configured_read_only_is_enabled() {
        let runtime = DiskRuntime::new_network(
            "disk-1".to_string(),
            "network-disk".to_string(),
            false,
            "zydn://127.0.0.1:9001".to_string(),
            "A1b2C3d4E5f6G7h8".to_string(),
            "claim-1".to_string(),
            4096,
            true,
            false,
            true,
            false,
        );

        assert_eq!(runtime.network_cache_enabled(), Some(false));
    }

    #[test]
    fn set_user_config_forces_cache_off_when_configured_read_only_is_enabled() {
        let mut runtime = DiskRuntime::new_network(
            "disk-1".to_string(),
            "network-disk".to_string(),
            false,
            "zydn://127.0.0.1:9001".to_string(),
            "A1b2C3d4E5f6G7h8".to_string(),
            "claim-1".to_string(),
            4096,
            true,
            false,
            false,
            false,
        );

        runtime.set_user_config("network-disk".to_string(), false, true);

        assert!(runtime.configured_read_only());
        assert_eq!(runtime.network_cache_enabled(), Some(false));
    }
}
