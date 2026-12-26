use std::convert::TryFrom;
use std::fmt;
use std::fs;
use std::io;
use std::path::PathBuf;
use std::sync::RwLock;
use std::sync::RwLockReadGuard;
use std::sync::RwLockWriteGuard;

use serde::Deserialize;
use serde::Serialize;
use serde_json::Value;

pub const CONFIG_VERSION: u32 = 5;
const CONFIG_FILE_NAME: &str = "client.json";
pub const THEME_MODES: [&str; 2] = ["dark", "light"];
pub const THEME_COLORS: [&str; 6] = [
    "higanRed",
    "coralOrange",
    "sunsetGold",
    "mintGreen",
    "moonlightBlue",
    "twilightPurple",
];

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub enum PersistedMemoryMediaKind {
    DenseMem,
    SparseMem,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(tag = "kind", rename_all = "camelCase")]
pub enum PersistedDiskMediaConfig {
    Memory {
        #[serde(rename = "memoryKind")]
        memory_kind: PersistedMemoryMediaKind,
        #[serde(rename = "capacityBytes")]
        capacity_bytes: u64,
    },
    File {
        #[serde(rename = "filePath")]
        file_path: String,
    },
    Network {
        #[serde(rename = "serverUrl")]
        server_url: String,
        #[serde(rename = "remoteDiskId")]
        remote_disk_id: String,
        #[serde(rename = "authMaterial")]
        auth_material: String,
        #[serde(rename = "capacityBytes")]
        capacity_bytes: u64,
        #[serde(rename = "sourceReadOnly")]
        source_read_only: bool,
        #[serde(rename = "cacheEnabled", default)]
        cache_enabled: bool,
        #[serde(rename = "compressionEnabled", default)]
        compression_enabled: bool,
    },
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct PersistedDiskRecord {
    pub local_disk_id: String,
    pub disk_name: String,
    pub auto_mount: bool,
    pub configured_read_only: bool,
    pub media: PersistedDiskMediaConfig,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct PersistedAppSessionConfig {
    pub heartbeat_interval_ms: u32,
    pub initial_response_queue_capacity: u32,
    pub initial_session_notice_queue_capacity: u32,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct PersistedTheme {
    #[serde(default)]
    pub mode: String,
    #[serde(default)]
    pub color: String,
}

impl PersistedTheme {
    pub fn is_supported(&self) -> bool {
        THEME_MODES.iter().any(|mode| *mode == self.mode)
            && THEME_COLORS.iter().any(|color| *color == self.color)
    }

    pub fn validated(self) -> Option<Self> {
        if self.is_supported() {
            Some(self)
        } else {
            None
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct PersistedClientConfig {
    pub version: u32,
    pub session_config: PersistedAppSessionConfig,
    pub disks: Vec<PersistedDiskRecord>,
    #[serde(default)]
    pub theme: Option<PersistedTheme>,
}

impl Default for PersistedClientConfig {
    fn default() -> Self {
        Self {
            version: CONFIG_VERSION,
            session_config: PersistedAppSessionConfig {
                heartbeat_interval_ms:
                    crate::backend::config_service::DEFAULT_HEARTBEAT_INTERVAL_MS,
                initial_response_queue_capacity: backend_rust::SessionConfig::default()
                    .initial_response_queue_capacity,
                initial_session_notice_queue_capacity: backend_rust::SessionConfig::default()
                    .initial_session_notice_queue_capacity,
            },
            disks: Vec::new(),
            theme: None,
        }
    }
}

#[derive(Debug)]
pub enum ClientConfigStoreError {
    HomeDirectoryNotFound,
    UnsupportedVersion(u32),
    CreateDirectoryFailed {
        path: PathBuf,
        source: io::Error,
    },
    ReadFailed {
        path: PathBuf,
        source: io::Error,
    },
    WriteFailed {
        path: PathBuf,
        source: io::Error,
    },
    ParseFailed {
        path: PathBuf,
        source: serde_json::Error,
    },
    SerializeFailed(serde_json::Error),
}

impl fmt::Display for ClientConfigStoreError {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::HomeDirectoryNotFound => write!(formatter, "home directory not found"),
            Self::UnsupportedVersion(version) => {
                write!(formatter, "unsupported config version: {}", version)
            }
            Self::CreateDirectoryFailed { path, source } => {
                write!(
                    formatter,
                    "create directory failed: {} ({})",
                    path.display(),
                    source
                )
            }
            Self::ReadFailed { path, source } => {
                write!(
                    formatter,
                    "read config failed: {} ({})",
                    path.display(),
                    source
                )
            }
            Self::WriteFailed { path, source } => {
                write!(
                    formatter,
                    "write config failed: {} ({})",
                    path.display(),
                    source
                )
            }
            Self::ParseFailed { path, source } => {
                write!(
                    formatter,
                    "parse config failed: {} ({})",
                    path.display(),
                    source
                )
            }
            Self::SerializeFailed(source) => {
                write!(formatter, "serialize config failed: {}", source)
            }
        }
    }
}

/// Serializes access to `client.json` inside this process.
///
/// The client is a single-process host, so a process-wide lock is sufficient:
/// every writer takes it exclusively for the whole load-modify-save cycle, and
/// readers take it shared so they never observe a half-written file. No
/// cross-process file lock is used; the config file has exactly one owner
/// process.
static CLIENT_CONFIG_LOCK: RwLock<()> = RwLock::new(());

fn acquire_read_lock() -> RwLockReadGuard<'static, ()> {
    CLIENT_CONFIG_LOCK
        .read()
        .unwrap_or_else(|poisoned| poisoned.into_inner())
}

fn acquire_write_lock() -> RwLockWriteGuard<'static, ()> {
    CLIENT_CONFIG_LOCK
        .write()
        .unwrap_or_else(|poisoned| poisoned.into_inner())
}

pub fn load_client_config() -> Result<PersistedClientConfig, ClientConfigStoreError> {
    let _guard = acquire_read_lock();
    load_client_config_unlocked()
}

/// Applies `update` to the latest persisted config and writes the result back
/// while holding the process-wide write lock.
///
/// This is the only write entry point. Callers that own a single field (theme,
/// disks, session config, ...) must go through it, so concurrent updates are
/// serialized and merge instead of overwriting each other.
///
/// `update` runs while the write lock is held and must not call back into this
/// module (a nested load would deadlock on the same lock).
pub(crate) fn update_client_config(
    update: impl FnOnce(&mut PersistedClientConfig),
) -> Result<PersistedClientConfig, ClientConfigStoreError> {
    let _guard = acquire_write_lock();
    let mut config = load_client_config_unlocked()?;
    update(&mut config);
    config.version = CONFIG_VERSION;
    save_client_config_unlocked(&config)?;
    Ok(config)
}

fn load_client_config_unlocked() -> Result<PersistedClientConfig, ClientConfigStoreError> {
    let path = resolve_client_config_path()?;
    if !path.is_file() {
        return Ok(PersistedClientConfig::default());
    }

    let text = fs::read_to_string(&path).map_err(|source| ClientConfigStoreError::ReadFailed {
        path: path.clone(),
        source,
    })?;
    let config_value: Value =
        serde_json::from_str(&text).map_err(|source| ClientConfigStoreError::ParseFailed {
            path: path.clone(),
            source,
        })?;
    let version = config_value
        .get("version")
        .and_then(Value::as_u64)
        .and_then(|value| u32::try_from(value).ok())
        .unwrap_or(0);

    match version {
        CONFIG_VERSION => {
            let config: PersistedClientConfig =
                serde_json::from_value(config_value).map_err(|source| {
                    ClientConfigStoreError::ParseFailed {
                        path: path.clone(),
                        source,
                    }
                })?;
            Ok(config)
        }
        other => Err(ClientConfigStoreError::UnsupportedVersion(other)),
    }
}

fn atomic_write(path: &std::path::Path, data: &[u8]) -> io::Result<()> {
    use std::io::Write;
    let mut tmp = crate::pending_file::PendingFile::create(path)?;
    tmp.file().write_all(data)?;
    tmp.file().sync_all()?;
    tmp.replace(path)
}

fn save_client_config_unlocked(
    config: &PersistedClientConfig,
) -> Result<(), ClientConfigStoreError> {
    let path = resolve_client_config_path()?;
    if let Some(parent) = path.parent() {
        fs::create_dir_all(parent).map_err(|source| {
            ClientConfigStoreError::CreateDirectoryFailed {
                path: parent.to_path_buf(),
                source,
            }
        })?;
    }

    let text =
        serde_json::to_string_pretty(config).map_err(ClientConfigStoreError::SerializeFailed)?;
    atomic_write(&path, text.as_bytes()).map_err(|source| ClientConfigStoreError::WriteFailed {
        path: path.clone(),
        source,
    })?;
    Ok(())
}

pub fn resolve_client_config_path() -> Result<PathBuf, ClientConfigStoreError> {
    let yumedisk_directory = crate::host_paths::resolve_yumedisk_root()
        .ok_or(ClientConfigStoreError::HomeDirectoryNotFound)?;

    Ok(yumedisk_directory.join(CONFIG_FILE_NAME))
}

#[cfg(test)]
mod tests {
    use serde_json::json;

    use super::PersistedClientConfig;
    use super::PersistedDiskMediaConfig;

    #[test]
    fn legacy_file_kind_is_ignored_when_restoring_file_disks() {
        let config: PersistedClientConfig = serde_json::from_value(json!({
            "version": 5,
            "sessionConfig": {
                "heartbeatIntervalMs": 1000,
                "initialResponseQueueCapacity": 16,
                "initialSessionNoticeQueueCapacity": 8
            },
            "disks": [{
                "localDiskId": "disk-1",
                "diskName": "file-disk",
                "autoMount": false,
                "configuredReadOnly": false,
                "media": {
                    "kind": "file",
                    "fileKind": "rawFile",
                    "filePath": "D:\\Images\\archive.raw"
                }
            }]
        }))
        .expect("legacy config should parse");

        match &config.disks[0].media {
            PersistedDiskMediaConfig::File { file_path } => {
                assert_eq!(file_path, "D:\\Images\\archive.raw");
            }
            other => panic!("expected file config, got {other:?}"),
        }
    }

    #[test]
    fn network_disk_flags_default_to_false_when_missing_from_config() {
        let config: PersistedClientConfig = serde_json::from_value(json!({
            "version": 5,
            "sessionConfig": {
                "heartbeatIntervalMs": 1000,
                "initialResponseQueueCapacity": 16,
                "initialSessionNoticeQueueCapacity": 8
            },
            "disks": [{
                "localDiskId": "disk-1",
                "diskName": "network-disk",
                "autoMount": false,
                "configuredReadOnly": false,
                "media": {
                    "kind": "network",
                    "serverUrl": "zydn://127.0.0.1:9001",
                    "remoteDiskId": "A1b2C3d4E5f6G7h8",
                    "authMaterial": "claim-1",
                    "capacityBytes": 4096,
                    "sourceReadOnly": false
                }
            }]
        }))
        .expect("config should parse");

        match &config.disks[0].media {
            PersistedDiskMediaConfig::Network {
                cache_enabled,
                compression_enabled,
                ..
            } => {
                assert!(!cache_enabled);
                assert!(!compression_enabled);
            }
            other => panic!("expected network config, got {other:?}"),
        }
    }
}

#[test]
fn replacing_the_config_keeps_only_the_committed_file() {
    let dir = std::env::temp_dir().join(format!(
        "yd-config-{}-{}",
        std::process::id(),
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap()
            .as_nanos()
    ));
    fs::create_dir(&dir).unwrap();
    let path = dir.join("client.json");
    atomic_write(&path, b"one").unwrap();
    atomic_write(&path, b"two").unwrap();
    assert_eq!(std::fs::read(&path).unwrap(), b"two");
    assert_eq!(dir.read_dir().unwrap().count(), 1);
    fs::remove_file(path).unwrap();
    fs::remove_dir(dir).unwrap();
}
