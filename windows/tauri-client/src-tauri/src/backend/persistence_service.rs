use std::collections::BTreeSet;
use std::path::Component;
use std::path::Path;
use std::path::PathBuf;

use backend_rust::Media;
use backend_rust::SessionConfig;
use img_host::ImgHost;
use img_host::ImgHostError;
use img_host::OpenedDisk;
use network_core::ServerUrl;

use crate::api_error::ApiError;
use crate::backend::config_service;
use crate::backend::session_slot::SessionSlot;
use host_media::SparseMemoryMedia;
use crate::state::client_config;
use crate::state::client_config::ClientConfigStoreError;
use crate::state::client_config::PersistedClientConfig;
use crate::state::client_config::PersistedDiskMediaConfig;
use crate::state::client_config::PersistedDiskRecord;
use crate::state::client_config::PersistedMemoryMediaKind;
use crate::state::client_config::PersistedTheme;
use crate::state::disk_runtime::DiskRuntime;
use crate::state::disk_runtime::DiskRuntimeStore;
use host_media::DenseMemoryMedia;
use host_media::DenseMemoryMediaError;
use host_media::RawFileMediaError;

pub(crate) const DUPLICATE_FILE_REASON: &str = "文件路径重复";
use crate::state::disk_runtime::MemoryMediaKind;

pub struct RestoredClientState {
    pub session_config: SessionConfig,
    pub disk_runtime_store: DiskRuntimeStore,
}

pub fn load_client_state(img_host: &ImgHost) -> Result<RestoredClientState, ApiError> {
    let persisted_config = client_config::load_client_config().map_err(map_client_config_error)?;
    let session_config = SessionConfig {
        initial_response_queue_capacity: persisted_config
            .session_config
            .initial_response_queue_capacity,
        initial_session_notice_queue_capacity: persisted_config
            .session_config
            .initial_session_notice_queue_capacity,
    };
    let restored_runtime = build_restored_runtime_store(persisted_config, img_host)?;

    Ok(RestoredClientState {
        session_config,
        disk_runtime_store: restored_runtime.disk_runtime_store,
    })
}

pub fn save_client_state(
    backend: &SessionSlot,
    runtime_store: &mut DiskRuntimeStore,
) -> Result<(), ApiError> {
    let session_config = map_session_config(backend.session_config());
    let disks = runtime_store
        .snapshots()
        .into_iter()
        .map(map_persisted_disk_record)
        .collect();

    // `update_client_config` re-reads the file under the same write lock that
    // `save_client_theme` uses, so disk-driven saves keep the persisted theme
    // and concurrent theme saves are serialized instead of overwritten.
    client_config::update_client_config(|persisted_config| {
        persisted_config.session_config = session_config;
        persisted_config.disks = disks;
    })
    .map(|_config| ())
    .map_err(map_client_config_error)
}

pub fn load_client_theme() -> Result<Option<PersistedTheme>, ApiError> {
    let persisted_config = client_config::load_client_config().map_err(map_client_config_error)?;

    Ok(persisted_config.theme.and_then(PersistedTheme::validated))
}

pub fn save_client_theme(mode: &str, color: &str) -> Result<(), ApiError> {
    let theme = PersistedTheme {
        mode: mode.to_string(),
        color: color.to_string(),
    };
    if !theme.is_supported() {
        return Err(ApiError::new(
            "client-theme-invalid",
            "不支持的主题配置",
            Some(format!("mode={} color={}", mode, color)),
        ));
    }

    // Re-read under the writer lock and only replace the theme, so a concurrent
    // disk-state save cannot be clobbered by this update.
    client_config::update_client_config(|persisted_config| {
        persisted_config.theme = Some(theme);
    })
    .map(|_config| ())
    .map_err(map_client_config_error)
}

fn build_restored_runtime_store(
    persisted_config: PersistedClientConfig,
    img_host: &ImgHost,
) -> Result<RestoredRuntimeStore, ApiError> {
    let mut runtime_store = DiskRuntimeStore::default();
    let mut local_disk_ids = BTreeSet::new();
    let mut restored_file_paths = BTreeSet::new();

    for persisted_disk in persisted_config.disks {
        if !local_disk_ids.insert(persisted_disk.local_disk_id.clone()) {
            return Err(ApiError::new(
                "client-config-duplicate-disk-id",
                "配置文件中存在重复磁盘标识",
                Some(persisted_disk.local_disk_id),
            ));
        }

        let runtime = restore_disk_runtime(persisted_disk, &mut restored_file_paths, img_host)?;
        runtime_store.insert_runtime(runtime);
    }

    Ok(RestoredRuntimeStore {
        disk_runtime_store: runtime_store,
    })
}

struct RestoredRuntimeStore {
    disk_runtime_store: DiskRuntimeStore,
}

fn restore_disk_runtime(
    persisted_disk: PersistedDiskRecord,
    restored_file_paths: &mut BTreeSet<String>,
    img_host: &ImgHost,
) -> Result<DiskRuntime, ApiError> {
    match persisted_disk.media {
        PersistedDiskMediaConfig::Memory {
            memory_kind,
            capacity_bytes,
        } => {
            let memory_kind = match memory_kind {
                PersistedMemoryMediaKind::DenseMem => MemoryMediaKind::DenseMem,
                PersistedMemoryMediaKind::SparseMem => MemoryMediaKind::SparseMem,
            };
            let media = create_memory_media(memory_kind, capacity_bytes)?;

            Ok(DiskRuntime::new_memory(
                persisted_disk.local_disk_id,
                persisted_disk.disk_name,
                persisted_disk.auto_mount,
                persisted_disk.configured_read_only,
                memory_kind,
                capacity_bytes,
                media,
            ))
        }
        PersistedDiskMediaConfig::File { file_path } => {
            let normalized_file_path = match normalize_full_file_path(&file_path) {
                Ok(value) => value,
                Err(_error) => {
                    return Ok(DiskRuntime::new_file(
                        persisted_disk.local_disk_id,
                        persisted_disk.disk_name,
                        persisted_disk.auto_mount,
                        persisted_disk.configured_read_only,
                        file_path,
                        0,
                        false,
                        crate::state::disk_runtime::DiskRuntimeStatus::Unmounted,
                        None,
                    ));
                }
            };

            if !restored_file_paths.insert(normalized_file_path) {
                return Ok(DiskRuntime::new_file(
                    persisted_disk.local_disk_id,
                    persisted_disk.disk_name,
                    persisted_disk.auto_mount,
                    persisted_disk.configured_read_only,
                    file_path,
                    0,
                    false,
                    crate::state::disk_runtime::DiskRuntimeStatus::Unmounted,
                    None,
                ));
            }

            match probe_file_media(img_host, &file_path) {
                Ok(probe) => Ok(DiskRuntime::new_file(
                    persisted_disk.local_disk_id,
                    persisted_disk.disk_name,
                    persisted_disk.auto_mount,
                    persisted_disk.configured_read_only,
                    file_path,
                    probe.capacity_bytes,
                    probe.read_only,
                    crate::state::disk_runtime::DiskRuntimeStatus::Unmounted,
                    None,
                )),
                Err(_error) => Ok(DiskRuntime::new_file(
                    persisted_disk.local_disk_id,
                    persisted_disk.disk_name,
                    persisted_disk.auto_mount,
                    persisted_disk.configured_read_only,
                    file_path,
                    0,
                    false,
                    crate::state::disk_runtime::DiskRuntimeStatus::Unmounted,
                    None,
                )),
            }
        }
        PersistedDiskMediaConfig::Network {
            server_url,
            remote_disk_id,
            auth_material,
            capacity_bytes,
            source_read_only,
            cache_enabled,
            compression_enabled,
        } => {
            let server_url = ServerUrl::parse(&server_url).map_err(|error| {
                ApiError::new(
                    "client-config-invalid-server-url",
                    "配置文件中的服务器 URL 无效",
                    Some(format!("server_url={server_url} error={error}")),
                )
            })?;
            Ok(DiskRuntime::new_network(
                persisted_disk.local_disk_id,
                persisted_disk.disk_name,
                persisted_disk.auto_mount,
                server_url.to_string(),
                remote_disk_id,
                auth_material,
                capacity_bytes,
                cache_enabled,
                compression_enabled,
                persisted_disk.configured_read_only,
                source_read_only,
            ))
        }
    }
}

fn map_session_config(session_config: SessionConfig) -> client_config::PersistedAppSessionConfig {
    client_config::PersistedAppSessionConfig {
        heartbeat_interval_ms: config_service::DEFAULT_HEARTBEAT_INTERVAL_MS,
        initial_response_queue_capacity: session_config.initial_response_queue_capacity,
        initial_session_notice_queue_capacity: session_config.initial_session_notice_queue_capacity,
    }
}

fn map_persisted_disk_record(
    snapshot: crate::state::disk_runtime::DiskRuntimeSnapshot,
) -> PersistedDiskRecord {
    PersistedDiskRecord {
        local_disk_id: snapshot.local_disk_id,
        disk_name: snapshot.disk_name,
        auto_mount: snapshot.auto_mount,
        configured_read_only: snapshot.configured_read_only,
        media: match snapshot.media {
            crate::state::disk_runtime::DiskMediaConfig::Memory {
                memory_kind,
                capacity_bytes,
            } => PersistedDiskMediaConfig::Memory {
                memory_kind: match memory_kind {
                    MemoryMediaKind::DenseMem => PersistedMemoryMediaKind::DenseMem,
                    MemoryMediaKind::SparseMem => PersistedMemoryMediaKind::SparseMem,
                },
                capacity_bytes,
            },
            crate::state::disk_runtime::DiskMediaConfig::File { file_path, .. } => {
                PersistedDiskMediaConfig::File { file_path }
            }
            crate::state::disk_runtime::DiskMediaConfig::Network {
                server_url,
                remote_disk_id,
                auth_material,
                capacity_bytes,
                cache_enabled,
                compression_enabled,
            } => PersistedDiskMediaConfig::Network {
                server_url,
                remote_disk_id,
                auth_material,
                capacity_bytes,
                source_read_only: snapshot.source_read_only,
                cache_enabled,
                compression_enabled,
            },
        },
    }
}

fn create_memory_media(
    memory_kind: MemoryMediaKind,
    capacity_bytes: u64,
) -> Result<std::sync::Arc<dyn Media>, ApiError> {
    match memory_kind {
        MemoryMediaKind::DenseMem => DenseMemoryMedia::new(capacity_bytes)
            .map(|media| std::sync::Arc::new(media) as std::sync::Arc<dyn Media>)
            .map_err(|error| map_dense_memory_media_error(error, capacity_bytes)),
        MemoryMediaKind::SparseMem => Ok(std::sync::Arc::new(SparseMemoryMedia::new(capacity_bytes))),
    }
}

pub struct FileProbe {
    pub capacity_bytes: u64,
    pub read_only: bool,
}

pub(crate) fn normalize_full_file_path(file_path: &str) -> Result<String, ApiError> {
    let trimmed = file_path.trim();
    if trimmed.is_empty() {
        return Err(ApiError::new("invalid-file-path", "文件路径不能为空", None));
    }

    let raw_path = PathBuf::from(trimmed);
    let absolute_path = if raw_path.is_absolute() {
        raw_path
    } else {
        std::env::current_dir()
            .map_err(|io_error| {
                ApiError::new(
                    "invalid-file-path",
                    "无法解析文件路径",
                    Some(io_error.to_string()),
                )
            })?
            .join(raw_path)
    };

    let normalized_path = normalize_path_components(&absolute_path);
    let normalized_text = normalized_path.display().to_string();

    if cfg!(windows) {
        Ok(normalized_text.to_ascii_lowercase())
    } else {
        Ok(normalized_text)
    }
}

pub fn probe_file_media(img_host: &ImgHost, file_path: &str) -> Result<FileProbe, ApiError> {
    let opened = img_host
        .open_existing(
            Path::new(file_path),
            false,
            config_service::query_disk_sector_size_bytes(),
        )
        .map_err(map_img_host_error)?;
    let probe = FileProbe {
        capacity_bytes: opened.size_bytes,
        read_only: opened.read_only,
    };
    drop(opened);
    Ok(probe)
}

pub fn open_file_media(
    img_host: &ImgHost,
    file_path: &str,
    force_read_only: bool,
) -> Result<OpenedDisk, ApiError> {
    img_host
        .open_existing(
            Path::new(file_path),
            force_read_only,
            config_service::query_disk_sector_size_bytes(),
        )
        .map_err(map_img_host_error)
}

pub fn map_img_host_error(error: ImgHostError) -> ApiError {
    match error {
        ImgHostError::FileNotFound { path } => ApiError::new(
            "invalid-file-path",
            "文件路径必须指向已存在文件",
            Some(path.display().to_string()),
        ),
        ImgHostError::NoMatchingFormat {
            extension,
            path,
            load_errors,
        } => {
            let mut detail = format!("{} | extension={}", path.display(), extension);
            if !load_errors.is_empty() {
                let errors = load_errors
                    .iter()
                    .map(ToString::to_string)
                    .collect::<Vec<_>>()
                    .join("; ");
                detail.push_str(&format!(" | pluginLoadErrors={errors}"));
            }
            ApiError::new("file-format-not-found", "未找到匹配的文件格式", Some(detail))
        }
        ImgHostError::FormatNotFound { format } => ApiError::new(
            "file-format-not-found",
            "文件格式未加载",
            Some(format!("format={format}")),
        ),
        ImgHostError::RawFormatNotSupported { format } => ApiError::new(
            "invalid-file-format",
            "该文件格式不支持此操作",
            Some(format!("format={format}")),
        ),
        ImgHostError::InvalidFormatName { format } => ApiError::new(
            "invalid-file-format",
            "文件格式无效",
            Some(format!("format={format}")),
        ),
        ImgHostError::PluginOpenFailed {
            format,
            plugin_file,
            path,
            status,
            status_text,
        } => ApiError::new(
            "file-format-open-failed",
            "无法打开文件盘",
            Some(format!(
                "{} | format={} | plugin={} | status={} ({})",
                path.display(),
                format,
                plugin_file,
                status,
                status_text
            )),
        ),
        ImgHostError::InvalidImage {
            format,
            plugin_file,
            path,
            status,
            status_text,
        } => ApiError::new(
            "invalid-image-file",
            "镜像文件无效",
            Some(format!(
                "{} | format={} | plugin={} | status={} ({})",
                path.display(),
                format,
                plugin_file,
                status,
                status_text
            )),
        ),
        ImgHostError::RawOpenFailed { path, error } => {
            map_raw_file_media_error(error, &path.display().to_string())
        }
        ImgHostError::InvalidCapacity { size_bytes } => ApiError::new(
            "invalid-file-capacity",
            "文件容量无效",
            Some(format!("sizeBytes={size_bytes}")),
        ),
        ImgHostError::InvalidPath { path } => ApiError::new(
            "invalid-file-path",
            "文件路径无效",
            Some(path.display().to_string()),
        ),
    }
}

fn map_dense_memory_media_error(error: DenseMemoryMediaError, capacity_bytes: u64) -> ApiError {
    match error {
        DenseMemoryMediaError::SizeExceedsProcessLimit => ApiError::new(
            "dense-memory-size-exceeds-process-limit",
            "denseMem 大小超出当前进程可分配范围",
            Some(capacity_bytes.to_string()),
        ),
        DenseMemoryMediaError::AllocationFailed => ApiError::new(
            "dense-memory-allocation-failed",
            "denseMem 分配失败",
            Some(capacity_bytes.to_string()),
        ),
    }
}

fn map_raw_file_media_error(error: RawFileMediaError, file_path: &str) -> ApiError {
    match error {
        RawFileMediaError::OpenFailed {
            read_write,
            read_only,
        } => ApiError::new(
            "raw-file-open-failed",
            "无法打开 RAW 文件",
            Some(format!(
                "{} | readWrite={} | readOnly={}",
                file_path, read_write, read_only
            )),
        ),
        RawFileMediaError::MetadataFailed(io_error) => ApiError::new(
            "raw-file-metadata-failed",
            "读取 RAW 文件信息失败",
            Some(format!("{} | {}", file_path, io_error)),
        ),
        RawFileMediaError::NoUsableCapacity { actual_size_bytes } => ApiError::new(
            "raw-file-no-usable-capacity",
            "RAW 文件不能为空",
            Some(format!("{} | actualBytes={}", file_path, actual_size_bytes)),
        ),
    }
}

fn normalize_path_components(path: &Path) -> PathBuf {
    let mut normalized = PathBuf::new();

    for component in path.components() {
        match component {
            Component::Prefix(prefix) => normalized.push(prefix.as_os_str()),
            Component::RootDir => normalized.push(component.as_os_str()),
            Component::CurDir => {}
            Component::ParentDir => {
                let _ = normalized.pop();
            }
            Component::Normal(segment) => normalized.push(segment),
        }
    }

    normalized
}

fn map_client_config_error(error: ClientConfigStoreError) -> ApiError {
    match error {
        ClientConfigStoreError::HomeDirectoryNotFound => ApiError::new(
            "client-config-home-directory-not-found",
            "无法定位用户家目录",
            None,
        ),
        ClientConfigStoreError::UnsupportedVersion(version) => ApiError::new(
            "client-config-unsupported-version",
            "配置文件版本不受支持",
            Some(version.to_string()),
        ),
        ClientConfigStoreError::CreateDirectoryFailed { path, source } => ApiError::new(
            "client-config-create-directory-failed",
            "创建配置目录失败",
            Some(format!("{} | {}", path.display(), source)),
        ),
        ClientConfigStoreError::ReadFailed { path, source } => ApiError::new(
            "client-config-read-failed",
            "读取配置文件失败",
            Some(format!("{} | {}", path.display(), source)),
        ),
        ClientConfigStoreError::WriteFailed { path, source } => ApiError::new(
            "client-config-write-failed",
            "写入配置文件失败",
            Some(format!("{} | {}", path.display(), source)),
        ),
        ClientConfigStoreError::ParseFailed { path, source } => ApiError::new(
            "client-config-parse-failed",
            "解析配置文件失败",
            Some(format!("{} | {}", path.display(), source)),
        ),
        ClientConfigStoreError::SerializeFailed(source) => ApiError::new(
            "client-config-serialize-failed",
            "序列化配置文件失败",
            Some(source.to_string()),
        ),
    }
}

#[cfg(test)]
mod tests {
    use std::fs;
    use std::path::PathBuf;
    use std::time::SystemTime;
    use std::time::UNIX_EPOCH;

    use img_host::ImgHost;

    use crate::state::client_config::PersistedAppSessionConfig;
    use crate::state::client_config::PersistedClientConfig;
    use crate::state::client_config::PersistedDiskMediaConfig;
    use crate::state::client_config::PersistedDiskRecord;
    use crate::state::disk_runtime::DiskRuntimeStatus;

    use super::build_restored_runtime_store;
    use super::normalize_full_file_path;

    #[test]
    fn normalize_full_file_path_collapses_relative_segments() {
        let current_dir = std::env::current_dir().expect("current dir should exist");
        let expected = current_dir.join("alpha").join("beta.img");
        let input = current_dir
            .join("alpha")
            .join(".")
            .join("gamma")
            .join("..")
            .join("beta.img");

        let normalized = normalize_full_file_path(&input.display().to_string())
            .expect("path normalization should succeed");

        assert_eq!(
            normalized,
            normalize_full_file_path(&expected.display().to_string())
                .expect("expected path should normalize"),
        );
    }

    #[test]
    fn restore_keeps_duplicate_file_path_runtime_unmounted() {
        let file_path = unique_test_file_path("restore_duplicate_file_path_runtime_invalid.img");
        fs::write(&file_path, vec![0u8; 4096]).expect("test file should be created");

        let normalized = normalize_full_file_path(&file_path.display().to_string())
            .expect("path normalization should succeed");
        let duplicate_path = if cfg!(windows) {
            normalized.to_ascii_uppercase()
        } else {
            normalized.clone()
        };
        let config = PersistedClientConfig {
            version: crate::state::client_config::CONFIG_VERSION,
            session_config: PersistedAppSessionConfig {
                heartbeat_interval_ms: 1000,
                initial_response_queue_capacity: 16,
                initial_session_notice_queue_capacity: 8,
            },
            theme: None,
            disks: vec![
                PersistedDiskRecord {
                    local_disk_id: "disk-1".to_string(),
                    disk_name: "primary".to_string(),
                    auto_mount: false,
                    configured_read_only: false,
                    media: PersistedDiskMediaConfig::File {
                        file_path: file_path.display().to_string(),
                    },
                },
                PersistedDiskRecord {
                    local_disk_id: "disk-2".to_string(),
                    disk_name: "duplicate".to_string(),
                    auto_mount: false,
                    configured_read_only: false,
                    media: PersistedDiskMediaConfig::File {
                        file_path: duplicate_path,
                    },
                },
            ],
        };

        let runtime_store = build_restored_runtime_store(config, &ImgHost::empty())
            .expect("restore should succeed with unmounted loser");
        let snapshots = runtime_store.disk_runtime_store.snapshots();

        assert_eq!(snapshots.len(), 2);
        assert_eq!(snapshots[0].status, DiskRuntimeStatus::Unmounted);
        assert_eq!(snapshots[1].status, DiskRuntimeStatus::Unmounted);

        let _ = fs::remove_file(file_path);
    }

    #[test]
    fn restore_accepts_valid_network_server_url() {
        let config = PersistedClientConfig {
            version: crate::state::client_config::CONFIG_VERSION,
            session_config: PersistedAppSessionConfig {
                heartbeat_interval_ms: 1000,
                initial_response_queue_capacity: 16,
                initial_session_notice_queue_capacity: 8,
            },
            theme: None,
            disks: vec![PersistedDiskRecord {
                local_disk_id: "disk-1".to_string(),
                disk_name: "network-disk".to_string(),
                auto_mount: false,
                configured_read_only: false,
                media: PersistedDiskMediaConfig::Network {
                    server_url: "zydn://127.0.0.1:9001".to_string(),
                    remote_disk_id: "remote-a".to_string(),
                    auth_material: "claim-a".to_string(),
                    capacity_bytes: 4096,
                    source_read_only: false,
                    cache_enabled: false,
                    compression_enabled: false,
                },
            }],
        };

        let restored = build_restored_runtime_store(config, &ImgHost::empty())
            .expect("restore should succeed for network disk");

        assert_eq!(restored.disk_runtime_store.snapshots().len(), 1);
    }

    fn unique_test_file_path(file_name: &str) -> PathBuf {
        let unique = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .expect("system time should be valid")
            .as_nanos();
        std::env::temp_dir().join(format!("{}_{}", unique, file_name))
    }
}
