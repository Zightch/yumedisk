use std::collections::BTreeMap;
use std::collections::BTreeSet;

use backend_rust::Media;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum MemoryMediaKind {
    DenseMem,
    SparseMem,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum FileMediaKind {
    RawFile,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum DiskRuntimeStatus {
    Unmounted,
    Mounted { target_id: u32 },
    Invalid { reason: String },
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum DiskMediaConfig {
    Memory {
        memory_kind: MemoryMediaKind,
        capacity_bytes: u64,
    },
    File {
        file_kind: FileMediaKind,
        file_path: String,
        capacity_bytes: u64,
    },
    Network {
        server_addr: String,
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
    pub read_split_bytes: u32,
    pub source_read_only: bool,
    pub status: DiskRuntimeStatus,
    pub media: DiskMediaConfig,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum NetworkServerTlsPolicyStatus {
    Decided { require_tls: bool },
    Undecided,
    Absent,
}

impl NetworkServerTlsPolicyStatus {
    pub fn decided_require_tls(self) -> Option<bool> {
        match self {
            Self::Decided { require_tls } => Some(require_tls),
            Self::Undecided | Self::Absent => None,
        }
    }
}

pub struct RemovedDiskRuntime {
    pub(crate) index: usize,
    pub(crate) runtime: DiskRuntime,
}

pub struct DiskRuntimeStore {
    next_disk_number: u64,
    runtimes: Vec<DiskRuntime>,
    network_server_require_tls: BTreeMap<String, bool>,
    undecided_network_servers: BTreeSet<String>,
}

pub struct DiskRuntime {
    pub(crate) local_disk_id: String,
    pub(crate) disk_name: String,
    pub(crate) auto_mount: bool,
    pub(crate) configured_read_only: bool,
    pub(crate) read_split_bytes: u32,
    pub(crate) source_read_only: bool,
    pub(crate) state: DiskRuntimeStatus,
    pub(crate) media_config: DiskMediaConfig,
    pub(crate) media: Option<Box<dyn Media>>,
}

impl Default for DiskRuntimeStore {
    fn default() -> Self {
        Self {
            next_disk_number: 1,
            runtimes: Vec::new(),
            network_server_require_tls: BTreeMap::new(),
            undecided_network_servers: BTreeSet::new(),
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

    pub fn find_runtime_mut_by_target_id(&mut self, target_id: u32) -> Option<&mut DiskRuntime> {
        self.runtimes
            .iter_mut()
            .find(|runtime| runtime.mounted_target_id() == Some(target_id))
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

    pub fn network_server_tls_policy_status(
        &self,
        server_addr: &str,
    ) -> NetworkServerTlsPolicyStatus {
        if let Some(require_tls) = self.network_server_require_tls.get(server_addr) {
            return NetworkServerTlsPolicyStatus::Decided {
                require_tls: *require_tls,
            };
        }

        if self.undecided_network_servers.contains(server_addr) {
            return NetworkServerTlsPolicyStatus::Undecided;
        }

        NetworkServerTlsPolicyStatus::Absent
    }

    pub fn set_network_server_require_tls(
        &mut self,
        server_addr: impl Into<String>,
        require_tls: bool,
    ) {
        let server_addr = server_addr.into();
        self.undecided_network_servers.remove(&server_addr);
        self.network_server_require_tls
            .insert(server_addr, require_tls);
    }

    pub fn mark_network_server_tls_policy_undecided(&mut self, server_addr: impl Into<String>) {
        let server_addr = server_addr.into();
        if self.network_server_require_tls.contains_key(&server_addr) {
            return;
        }
        self.undecided_network_servers.insert(server_addr);
    }

    pub fn clear_unreferenced_network_server_policies(&mut self) {
        let referenced_servers = self.referenced_network_server_addrs();
        self.network_server_require_tls
            .retain(|server_addr, _| referenced_servers.contains(server_addr));
        self.undecided_network_servers
            .retain(|server_addr| referenced_servers.contains(server_addr));
    }

    pub fn mark_missing_network_server_policies_undecided(&mut self) {
        for server_addr in self.referenced_network_server_addrs() {
            if !self.network_server_require_tls.contains_key(&server_addr) {
                self.undecided_network_servers.insert(server_addr);
            }
        }
    }

    pub fn persisted_network_server_require_tls(&self) -> BTreeMap<String, bool> {
        self.network_server_require_tls.clone()
    }

    pub fn undecided_network_server_addrs(&self) -> Vec<String> {
        self.undecided_network_servers.iter().cloned().collect()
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

    fn referenced_network_server_addrs(&self) -> BTreeSet<String> {
        self.runtimes
            .iter()
            .filter_map(|runtime| runtime.server_addr().map(|value| value.to_string()))
            .collect()
    }
}

impl DiskRuntime {
    pub fn new_memory(
        local_disk_id: String,
        disk_name: String,
        auto_mount: bool,
        configured_read_only: bool,
        read_split_bytes: u32,
        memory_kind: MemoryMediaKind,
        capacity_bytes: u64,
        media: Box<dyn Media>,
    ) -> Self {
        Self {
            local_disk_id,
            disk_name,
            auto_mount,
            configured_read_only,
            read_split_bytes,
            source_read_only: false,
            state: DiskRuntimeStatus::Unmounted,
            media_config: DiskMediaConfig::Memory {
                memory_kind,
                capacity_bytes,
            },
            media: Some(media),
        }
    }

    pub fn new_file(
        local_disk_id: String,
        disk_name: String,
        auto_mount: bool,
        configured_read_only: bool,
        read_split_bytes: u32,
        file_kind: FileMediaKind,
        file_path: String,
        capacity_bytes: u64,
        source_read_only: bool,
        status: DiskRuntimeStatus,
        media: Option<Box<dyn Media>>,
    ) -> Self {
        Self {
            local_disk_id,
            disk_name,
            auto_mount,
            configured_read_only,
            read_split_bytes,
            source_read_only,
            state: status,
            media_config: DiskMediaConfig::File {
                file_kind,
                file_path,
                capacity_bytes,
            },
            media,
        }
    }

    pub fn new_network(
        local_disk_id: String,
        disk_name: String,
        auto_mount: bool,
        server_addr: String,
        remote_disk_id: String,
        auth_material: String,
        capacity_bytes: u64,
        cache_enabled: bool,
        compression_enabled: bool,
        configured_read_only: bool,
        read_split_bytes: u32,
        source_read_only: bool,
    ) -> Self {
        Self {
            local_disk_id,
            disk_name,
            auto_mount,
            configured_read_only,
            read_split_bytes,
            source_read_only,
            state: DiskRuntimeStatus::Invalid {
                reason: "网络盘会话未打开".to_string(),
            },
            media_config: DiskMediaConfig::Network {
                server_addr,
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
        read_split_bytes: u32,
    ) {
        self.disk_name = disk_name;
        self.auto_mount = auto_mount;
        self.configured_read_only = configured_read_only;
        self.read_split_bytes = read_split_bytes;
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

    pub fn read_split_bytes(&self) -> u32 {
        self.read_split_bytes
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

    pub fn mounted_target_id(&self) -> Option<u32> {
        match self.status() {
            DiskRuntimeStatus::Mounted { target_id } => Some(*target_id),
            DiskRuntimeStatus::Unmounted | DiskRuntimeStatus::Invalid { .. } => None,
        }
    }

    pub fn invalid_reason(&self) -> Option<&str> {
        match self.status() {
            DiskRuntimeStatus::Invalid { reason } => Some(reason.as_str()),
            DiskRuntimeStatus::Unmounted | DiskRuntimeStatus::Mounted { .. } => None,
        }
    }

    pub fn is_memory(&self) -> bool {
        matches!(self.media_config, DiskMediaConfig::Memory { .. })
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

    pub fn server_addr(&self) -> Option<&str> {
        match &self.media_config {
            DiskMediaConfig::Network { server_addr, .. } => Some(server_addr.as_str()),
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

    pub fn take_media(&mut self) -> Option<Box<dyn Media>> {
        self.media.take()
    }

    pub fn restore_media(&mut self, media: Box<dyn Media>) {
        self.media = Some(media);
    }

    pub fn set_mounted(&mut self, target_id: u32) {
        self.state = DiskRuntimeStatus::Mounted { target_id };
    }

    pub fn set_unmounted(&mut self) {
        self.state = DiskRuntimeStatus::Unmounted;
    }

    pub fn set_memory_invalid(&mut self, reason: String) {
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
        self.state = DiskRuntimeStatus::Unmounted;
    }

    pub fn set_file_invalid(&mut self, reason: String) {
        if let DiskMediaConfig::File {
            capacity_bytes: current_capacity_bytes,
            ..
        } = &mut self.media_config
        {
            *current_capacity_bytes = 0;
        }
        self.source_read_only = false;
        self.state = DiskRuntimeStatus::Invalid { reason };
        self.media = None;
    }

    pub fn set_network_unmounted(&mut self, capacity_bytes: u64, source_read_only: bool) {
        self.refresh_network_metadata(capacity_bytes, source_read_only);
        self.state = DiskRuntimeStatus::Unmounted;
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

    pub fn set_network_invalid(&mut self, reason: String) {
        self.state = DiskRuntimeStatus::Invalid { reason };
        self.media = None;
    }

    pub fn network_key(&self) -> Option<(String, String)> {
        match &self.media_config {
            DiskMediaConfig::Network {
                server_addr,
                remote_disk_id,
                ..
            } => Some((server_addr.clone(), remote_disk_id.clone())),
            DiskMediaConfig::Memory { .. } | DiskMediaConfig::File { .. } => None,
        }
    }

    pub fn snapshot(&self) -> DiskRuntimeSnapshot {
        DiskRuntimeSnapshot {
            local_disk_id: self.local_disk_id().to_string(),
            disk_name: self.disk_name().to_string(),
            auto_mount: self.auto_mount(),
            configured_read_only: self.configured_read_only(),
            read_split_bytes: self.read_split_bytes(),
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
    use super::DiskRuntimeStore;
    use super::NetworkServerTlsPolicyStatus;

    #[test]
    fn new_network_forces_cache_off_when_configured_read_only_is_enabled() {
        let runtime = DiskRuntime::new_network(
            "disk-1".to_string(),
            "network-disk".to_string(),
            false,
            "127.0.0.1:9001".to_string(),
            "A1b2C3d4E5f6G7h8".to_string(),
            "claim-1".to_string(),
            4096,
            true,
            false,
            true,
            0,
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
            "127.0.0.1:9001".to_string(),
            "A1b2C3d4E5f6G7h8".to_string(),
            "claim-1".to_string(),
            4096,
            true,
            false,
            false,
            0,
            false,
        );

        runtime.set_user_config("network-disk".to_string(), false, true, 0);

        assert!(runtime.configured_read_only());
        assert_eq!(runtime.network_cache_enabled(), Some(false));
    }

    #[test]
    fn clear_unreferenced_network_server_policies_prunes_decided_and_undecided_servers() {
        let mut store = DiskRuntimeStore::default();
        let mut runtime = DiskRuntime::new_network(
            "disk-1".to_string(),
            "network-disk".to_string(),
            false,
            "127.0.0.1:9001".to_string(),
            "remote-a".to_string(),
            "claim-a".to_string(),
            4096,
            false,
            false,
            false,
            0,
            false,
        );
        runtime.set_network_unmounted(4096, false);
        store.insert_runtime(runtime);
        store.set_network_server_require_tls("127.0.0.1:9001", true);
        store.set_network_server_require_tls("127.0.0.1:9002", false);
        store.mark_network_server_tls_policy_undecided("127.0.0.1:9003");

        store.clear_unreferenced_network_server_policies();

        assert_eq!(
            store.network_server_tls_policy_status("127.0.0.1:9001"),
            NetworkServerTlsPolicyStatus::Decided { require_tls: true }
        );
        assert_eq!(
            store.network_server_tls_policy_status("127.0.0.1:9002"),
            NetworkServerTlsPolicyStatus::Absent
        );
        assert_eq!(
            store.network_server_tls_policy_status("127.0.0.1:9003"),
            NetworkServerTlsPolicyStatus::Absent
        );
    }

    #[test]
    fn mark_missing_network_server_policies_undecided_marks_referenced_server_without_policy() {
        let mut store = DiskRuntimeStore::default();
        let mut runtime = DiskRuntime::new_network(
            "disk-1".to_string(),
            "network-disk".to_string(),
            false,
            "127.0.0.1:9001".to_string(),
            "remote-a".to_string(),
            "claim-a".to_string(),
            4096,
            false,
            false,
            false,
            0,
            false,
        );
        runtime.set_network_unmounted(4096, false);
        store.insert_runtime(runtime);

        store.mark_missing_network_server_policies_undecided();

        assert_eq!(
            store.network_server_tls_policy_status("127.0.0.1:9001"),
            NetworkServerTlsPolicyStatus::Undecided
        );
        assert_eq!(
            store.undecided_network_server_addrs(),
            vec!["127.0.0.1:9001".to_string()]
        );
    }
}
