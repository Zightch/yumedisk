//! Shared application-layer image format registry.
//!
//! Both `rust-cli` and `tauri-client` load file disk formats through this
//! crate. Built-in `raw` is always available and uses `RawFileMedia`; other
//! formats are discovered from `yumedisk-img.<format>.dll` next to the host
//! executable, validated against the public plugin ABI, and wrapped in
//! `OtherFmtFileMedia`.

use std::collections::BTreeMap;
use std::ffi::CString;
use std::fmt;
use std::path::Path;
use std::path::PathBuf;
use std::sync::Arc;

use host_media::Media;
use backend_rust::SECTOR_ALIGNMENT_BYTES;
use host_media::OtherFmtFileMedia;
use host_media::OtherFmtFileMediaError;
use host_media::RawFileMedia;
use host_media::RawFileMediaError;

mod plugin;

use plugin::LoadedPlugin;

const BUILTIN_RAW_EXTENSIONS: [&str; 2] = [".img", ".raw"];

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum FormatSource {
    Builtin,
    Plugin,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u32)]
pub enum ImageState {
    Unknown = 0,
    Clean = 1,
    Repairable = 2,
    Unrepairable = 3,
}

impl ImageState {
    pub fn as_str(self) -> &'static str {
        match self {
            Self::Unknown => "unknown",
            Self::Clean => "clean",
            Self::Repairable => "repairable",
            Self::Unrepairable => "unrepairable",
        }
    }

    pub(crate) fn from_raw(value: u32) -> Self {
        match value {
            1 => Self::Clean,
            2 => Self::Repairable,
            3 => Self::Unrepairable,
            _ => Self::Unknown,
        }
    }
}

impl fmt::Display for ImageState {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        formatter.write_str(self.as_str())
    }
}

impl FormatSource {
    pub fn as_str(self) -> &'static str {
        match self {
            Self::Builtin => "builtin",
            Self::Plugin => "plugin",
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct FormatInfo {
    pub name: String,
    pub extensions: Vec<String>,
    pub source: FormatSource,
    pub plugin_file: Option<String>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum PluginLoadErrorKind {
    DirectoryUnreadable(String),
    ModuleLoadFailed(String),
    EntryMissing,
    NullDescription,
    AbiVersionMismatch { actual: u32, expected: u32 },
    StructSizeMismatch { actual: u32, expected: u32 },
    MissingOpen,
    ExtensionInvalid(String),
    ExtensionConflict { extension: String, existing: String },
}

impl fmt::Display for PluginLoadErrorKind {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::DirectoryUnreadable(error) => {
                write!(formatter, "cannot read plugin directory: {error}")
            }
            Self::ModuleLoadFailed(error) => write!(formatter, "load failed: {error}"),
            Self::EntryMissing => {
                write!(formatter, "missing entry symbol {}", plugin::ENTRY_SYMBOL)
            }
            Self::NullDescription => write!(formatter, "entry returned a null description"),
            Self::AbiVersionMismatch { actual, expected } => {
                write!(formatter, "ABI version {actual}, expected {expected}")
            }
            Self::StructSizeMismatch { actual, expected } => {
                write!(formatter, "description size {actual}, expected {expected}")
            }
            Self::MissingOpen => write!(formatter, "description has no open function"),
            Self::ExtensionInvalid(detail) => {
                write!(formatter, "invalid extension declaration: {detail}")
            }
            Self::ExtensionConflict {
                extension,
                existing,
            } => write!(formatter, "extension {extension} conflicts with {existing}"),
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct PluginLoadError {
    pub plugin_file: String,
    pub format: Option<String>,
    pub kind: PluginLoadErrorKind,
}

impl fmt::Display for PluginLoadError {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        match &self.format {
            Some(format) => write!(formatter, "{} ({format}): {}", self.plugin_file, self.kind),
            None => write!(formatter, "{}: {}", self.plugin_file, self.kind),
        }
    }
}

impl std::error::Error for PluginLoadError {}

#[derive(Debug)]
pub enum ImgHostError {
    FileNotFound {
        path: PathBuf,
    },
    NoMatchingFormat {
        extension: String,
        path: PathBuf,
        load_errors: Vec<PluginLoadError>,
    },
    FormatNotFound {
        format: String,
    },
    RawFormatNotSupported {
        format: String,
    },
    InvalidFormatName {
        format: String,
    },
    PluginOpenFailed {
        format: String,
        plugin_file: String,
        path: PathBuf,
        status: i32,
        status_text: &'static str,
        image_state: ImageState,
    },
    InvalidImage {
        format: String,
        plugin_file: String,
        path: PathBuf,
        status: i32,
        status_text: &'static str,
        image_state: ImageState,
    },
    RawOpenFailed {
        path: PathBuf,
        error: RawFileMediaError,
    },
    InvalidCapacity {
        size_bytes: u64,
    },
    InvalidPath {
        path: PathBuf,
    },
}

impl fmt::Display for ImgHostError {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::FileNotFound { path } => write!(formatter, "file not found: {}", path.display()),
            Self::NoMatchingFormat {
                extension,
                path,
                load_errors,
            } => {
                write!(
                    formatter,
                    "no format matches extension {extension} for {}",
                    path.display()
                )?;
                if load_errors.is_empty() {
                    write!(
                        formatter,
                        "; no loaded plugin declares this extension (place yumedisk-img.<format>.dll next to the executable)"
                    )?;
                } else {
                    write!(formatter, "; plugin load errors: ")?;
                    for (index, error) in load_errors.iter().enumerate() {
                        if index > 0 {
                            write!(formatter, "; ")?;
                        }
                        write!(formatter, "{error}")?;
                    }
                }
                Ok(())
            }
            Self::FormatNotFound { format } => {
                write!(formatter, "no loaded plugin named format {format}")
            }
            Self::RawFormatNotSupported { format } => write!(
                formatter,
                "format {format} is built in and is not created through a plugin"
            ),
            Self::InvalidFormatName { format } => {
                write!(formatter, "invalid format name: {format}")
            }
            Self::PluginOpenFailed {
                format,
                plugin_file,
                path,
                status,
                status_text,
                image_state,
            } => write!(
                formatter,
                "plugin {format} ({plugin_file}) failed to open {}: {status_text} (status {status}, image_state {image_state})",
                path.display()
            ),
            Self::InvalidImage {
                format,
                plugin_file,
                path,
                status,
                status_text,
                image_state,
            } => write!(
                formatter,
                "plugin {format} ({plugin_file}) rejected image {}: {status_text} (status {status}, image_state {image_state})",
                path.display()
            ),
            Self::RawOpenFailed { path, error } => match error {
                RawFileMediaError::OpenFailed {
                    read_write,
                    read_only,
                } => write!(
                    formatter,
                    "open raw file failed: {} | read_write={read_write} | read_only={read_only}",
                    path.display()
                ),
                RawFileMediaError::MetadataFailed(io_error) => write!(
                    formatter,
                    "read raw file metadata failed: {} | {io_error}",
                    path.display()
                ),
                RawFileMediaError::NoUsableCapacity { actual_size_bytes } => write!(
                    formatter,
                    "raw file must not be empty: {} | actual_bytes={actual_size_bytes}",
                    path.display()
                ),
            },
            Self::InvalidCapacity { size_bytes } => write!(
                formatter,
                "invalid image capacity {size_bytes}: must be greater than 0 and {SECTOR_ALIGNMENT_BYTES}-byte aligned"
            ),
            Self::InvalidPath { path } => {
                write!(formatter, "invalid image path: {}", path.display())
            }
        }
    }
}

impl std::error::Error for ImgHostError {}

/// A file disk media object opened through the registry.
pub struct OpenedDisk {
    pub media: Arc<dyn Media>,
    pub size_bytes: u64,
    pub read_only: bool,
    pub format: String,
}

pub struct ImgHost {
    plugins: Vec<Arc<LoadedPlugin>>,
    extensions: BTreeMap<String, Arc<LoadedPlugin>>,
    load_errors: Vec<PluginLoadError>,
}

impl ImgHost {
    pub fn empty() -> Self {
        Self {
            plugins: Vec::new(),
            extensions: BTreeMap::new(),
            load_errors: Vec::new(),
        }
    }

    pub fn load_from_exe_dir() -> Self {
        match std::env::current_exe()
            .ok()
            .and_then(|path| path.parent().map(Path::to_path_buf))
        {
            Some(directory) => Self::load_from_dir(directory),
            None => {
                let mut host = Self::empty();
                host.load_errors.push(PluginLoadError {
                    plugin_file: "<executable-dir>".to_string(),
                    format: None,
                    kind: PluginLoadErrorKind::DirectoryUnreadable(
                        "cannot determine executable directory".to_string(),
                    ),
                });
                host
            }
        }
    }

    pub fn load_from_dir(directory: impl AsRef<Path>) -> Self {
        let directory = directory.as_ref();
        let mut host = Self::empty();

        let entries = match std::fs::read_dir(directory) {
            Ok(entries) => entries,
            Err(error) => {
                host.load_errors.push(PluginLoadError {
                    plugin_file: directory.display().to_string(),
                    format: None,
                    kind: PluginLoadErrorKind::DirectoryUnreadable(error.to_string()),
                });
                return host;
            }
        };

        struct Candidate {
            file_name: String,
            format: String,
            path: PathBuf,
        }

        let mut candidates = Vec::new();
        for entry in entries {
            let entry = match entry {
                Ok(entry) => entry,
                Err(error) => {
                    host.load_errors.push(PluginLoadError {
                        plugin_file: directory.display().to_string(),
                        format: None,
                        kind: PluginLoadErrorKind::DirectoryUnreadable(error.to_string()),
                    });
                    continue;
                }
            };
            let file_name = entry.file_name();
            let Some(file_name) = file_name.to_str() else {
                continue;
            };
            let Some(format) = plugin::parse_plugin_filename(file_name) else {
                continue;
            };
            /* Built-in raw uses RawFileMedia and auto is reserved for automatic
            selection; neither plugin file is ever loaded in any ASCII case. */
            if format.eq_ignore_ascii_case("raw") || format.eq_ignore_ascii_case("auto") {
                continue;
            }
            let path = entry.path();
            if !path.is_file() {
                continue;
            }
            candidates.push(Candidate {
                file_name: file_name.to_string(),
                format,
                path,
            });
        }
        candidates.sort_by(|left, right| {
            left.file_name
                .to_ascii_lowercase()
                .cmp(&right.file_name.to_ascii_lowercase())
                .then_with(|| left.file_name.cmp(&right.file_name))
        });

        for candidate in candidates {
            match plugin::load_plugin(
                &candidate.path,
                candidate.format.clone(),
                candidate.file_name.clone(),
            ) {
                Ok(loaded) => {
                    let conflict = find_extension_conflict(&loaded.extensions, |extension| {
                        host.extensions
                            .get(extension)
                            .map(|plugin| plugin.file_name.clone())
                    });
                    if let Some((extension, existing)) = conflict {
                        host.load_errors.push(PluginLoadError {
                            plugin_file: candidate.file_name,
                            format: Some(candidate.format),
                            kind: PluginLoadErrorKind::ExtensionConflict {
                                extension,
                                existing,
                            },
                        });
                        continue;
                    }
                    let loaded = Arc::new(loaded);
                    for extension in &loaded.extensions {
                        host.extensions
                            .insert(extension.clone(), Arc::clone(&loaded));
                    }
                    host.plugins.push(loaded);
                }
                Err(kind) => host.load_errors.push(PluginLoadError {
                    plugin_file: candidate.file_name,
                    format: Some(candidate.format),
                    kind,
                }),
            }
        }

        host
    }

    pub fn formats(&self) -> Vec<FormatInfo> {
        let mut formats = Vec::with_capacity(self.plugins.len() + 1);
        formats.push(FormatInfo {
            name: "raw".to_string(),
            extensions: BUILTIN_RAW_EXTENSIONS
                .iter()
                .map(|extension| (*extension).to_string())
                .collect(),
            source: FormatSource::Builtin,
            plugin_file: None,
        });
        for plugin in &self.plugins {
            formats.push(FormatInfo {
                name: plugin.name.clone(),
                extensions: plugin.extensions.clone(),
                source: FormatSource::Plugin,
                plugin_file: Some(plugin.file_name.clone()),
            });
        }
        formats
    }

    pub fn load_errors(&self) -> &[PluginLoadError] {
        &self.load_errors
    }

    /// Resolve the format name for a path using the same extension rules as
    /// `open_existing`: `.img`, `.raw`, or a suffix-less path match built-in
    /// `raw`; other suffixes match a loaded plugin's declared extension.
    /// Unknown suffixes return `NoMatchingFormat`. The path does not need to
    /// exist.
    pub fn format_for_path(&self, path: &Path) -> Result<String, ImgHostError> {
        let path_text = path.to_str().ok_or_else(|| ImgHostError::InvalidPath {
            path: path.to_path_buf(),
        })?;
        match target_extension(path_text).as_deref() {
            None | Some(".img") | Some(".raw") => Ok("raw".to_string()),
            Some(extension) => match self.extensions.get(extension) {
                Some(plugin) => Ok(plugin.name.clone()),
                None => Err(ImgHostError::NoMatchingFormat {
                    extension: extension.to_string(),
                    path: path.to_path_buf(),
                    load_errors: self.load_errors.clone(),
                }),
            },
        }
    }

    /// Open an existing file disk, matching `.img`, `.raw`, or a suffix-less
    /// path to built-in raw and other suffixes to the loaded plugin that
    /// declares them.
    pub fn open_existing(
        &self,
        path: &Path,
        force_read_only: bool,
        sector_size: u32,
        repair: bool,
    ) -> Result<OpenedDisk, ImgHostError> {
        if !path.is_file() {
            return Err(ImgHostError::FileNotFound {
                path: path.to_path_buf(),
            });
        }
        let format = self.format_for_path(path)?;
        if format == "raw" {
            return self.open_raw(path, force_read_only, sector_size);
        }
        let plugin = match self.plugins.iter().find(|plugin| plugin.name == format) {
            Some(plugin) => Arc::clone(plugin),
            None => return Err(ImgHostError::FormatNotFound { format }),
        };
        self.open_plugin(plugin, path, force_read_only, sector_size, repair)
    }

    /// Create a new image through a loaded plugin with `MUST_CREATE`.
    ///
    /// Built-in raw creation is handled by the caller's existing raw file
    /// creation path and is rejected here.
    pub fn create_new_plugin(
        &self,
        format_name: &str,
        path: &Path,
        create_size_bytes: u64,
        sector_size: u32,
    ) -> Result<OpenedDisk, ImgHostError> {
        let format = plugin::normalize_format_name(format_name).ok_or_else(|| {
            ImgHostError::InvalidFormatName {
                format: format_name.to_string(),
            }
        })?;
        if format == "raw" {
            return Err(ImgHostError::RawFormatNotSupported { format });
        }
        let alignment = u64::from(SECTOR_ALIGNMENT_BYTES);
        if create_size_bytes == 0 || !create_size_bytes.is_multiple_of(alignment) {
            return Err(ImgHostError::InvalidCapacity {
                size_bytes: create_size_bytes,
            });
        }
        let path_text = path.to_str().ok_or_else(|| ImgHostError::InvalidPath {
            path: path.to_path_buf(),
        })?;
        let c_path = CString::new(path_text).map_err(|_| ImgHostError::InvalidPath {
            path: path.to_path_buf(),
        })?;
        let plugin = match self.plugins.iter().find(|plugin| plugin.name == format) {
            Some(plugin) => Arc::clone(plugin),
            None => return Err(ImgHostError::FormatNotFound { format }),
        };

        match plugin::invoke_open(
            &plugin,
            &c_path,
            plugin::IMG_OPEN_FLAG_MUST_CREATE,
            sector_size,
            create_size_bytes,
        ) {
            Ok(io) => {
                let size_bytes = io.io.size_bytes;
                let keepalive: Box<dyn Send + Sync> = Box::new(Arc::clone(&plugin));
                match OtherFmtFileMedia::new(io, keepalive, false) {
                    Ok(media) => Ok(OpenedDisk {
                        media: Arc::new(media),
                        size_bytes,
                        read_only: false,
                        format: plugin.name.clone(),
                    }),
                    Err(error) => Err(media_error(&plugin, path, size_bytes, error)),
                }
            }
            Err(error) => Err(plugin_open_error(
                &plugin,
                path,
                error.status,
                error.image_state,
            )),
        }
    }

    fn open_raw(
        &self,
        path: &Path,
        force_read_only: bool,
        sector_size: u32,
    ) -> Result<OpenedDisk, ImgHostError> {
        let media = RawFileMedia::open(path, force_read_only, sector_size).map_err(|error| {
            ImgHostError::RawOpenFailed {
                path: path.to_path_buf(),
                error,
            }
        })?;
        let size_bytes = media.size_bytes();
        let read_only = media.read_only();
        Ok(OpenedDisk {
            media: Arc::new(media),
            size_bytes,
            read_only,
            format: "raw".to_string(),
        })
    }

    fn open_plugin(
        &self,
        plugin: Arc<LoadedPlugin>,
        path: &Path,
        force_read_only: bool,
        sector_size: u32,
        repair: bool,
    ) -> Result<OpenedDisk, ImgHostError> {
        let path_text = path.to_str().ok_or_else(|| ImgHostError::InvalidPath {
            path: path.to_path_buf(),
        })?;
        let c_path = CString::new(path_text).map_err(|_| ImgHostError::InvalidPath {
            path: path.to_path_buf(),
        })?;

        let mut read_only = force_read_only;
        let mut flags = plugin::IMG_OPEN_FLAG_OPEN_EXISTING;
        if force_read_only {
            flags |= plugin::IMG_OPEN_FLAG_READ_ONLY;
        }
        if repair {
            flags |= plugin::IMG_OPEN_FLAG_SAFE_REPAIR;
        }
        let io = match plugin::invoke_open(&plugin, &c_path, flags, sector_size, 0) {
            Ok(io) => io,
            Err(error) if !force_read_only && error.status == plugin::IMG_STATUS_IO_ERROR => {
                match plugin::invoke_open(
                    &plugin,
                    &c_path,
                    plugin::IMG_OPEN_FLAG_OPEN_EXISTING | plugin::IMG_OPEN_FLAG_READ_ONLY,
                    sector_size,
                    0,
                ) {
                    Ok(io) => {
                        read_only = true;
                        io
                    }
                    Err(retry_error) => {
                        return Err(plugin_open_error(
                            &plugin,
                            path,
                            retry_error.status,
                            retry_error.image_state,
                        ));
                    }
                }
            }
            Err(error) => {
                return Err(plugin_open_error(
                    &plugin,
                    path,
                    error.status,
                    error.image_state,
                ));
            }
        };

        let size_bytes = io.io.size_bytes;
        let keepalive: Box<dyn Send + Sync> = Box::new(Arc::clone(&plugin));
        let media = OtherFmtFileMedia::new(io, keepalive, read_only)
            .map_err(|error| media_error(&plugin, path, size_bytes, error))?;
        Ok(OpenedDisk {
            media: Arc::new(media),
            size_bytes,
            read_only,
            format: plugin.name.clone(),
        })
    }
}

fn find_extension_conflict<F>(extensions: &[String], existing_name: F) -> Option<(String, String)>
where
    F: Fn(&str) -> Option<String>,
{
    for extension in extensions {
        if BUILTIN_RAW_EXTENSIONS.contains(&extension.as_str()) {
            return Some((extension.clone(), "built-in raw".to_string()));
        }
        if let Some(existing) = existing_name(extension) {
            return Some((extension.clone(), existing));
        }
    }
    None
}

fn target_extension(path: &str) -> Option<String> {
    let basename = path.rsplit(['/', '\\']).next().unwrap_or(path);
    let dot = basename.rfind('.')?;
    if dot + 1 == basename.len() {
        return None;
    }
    Some(basename[dot..].to_ascii_lowercase())
}

fn plugin_open_error(
    plugin: &LoadedPlugin,
    path: &Path,
    status: i32,
    image_state: ImageState,
) -> ImgHostError {
    let status_text = plugin::img_status_text(status);
    if status == plugin::IMG_STATUS_LAYOUT_ERROR {
        ImgHostError::InvalidImage {
            format: plugin.name.clone(),
            plugin_file: plugin.file_name.clone(),
            path: path.to_path_buf(),
            status,
            status_text,
            image_state,
        }
    } else {
        ImgHostError::PluginOpenFailed {
            format: plugin.name.clone(),
            plugin_file: plugin.file_name.clone(),
            path: path.to_path_buf(),
            status,
            status_text,
            image_state,
        }
    }
}

fn media_error(
    plugin: &LoadedPlugin,
    path: &Path,
    size_bytes: u64,
    error: OtherFmtFileMediaError,
) -> ImgHostError {
    match error {
        OtherFmtFileMediaError::IncompleteIo => ImgHostError::PluginOpenFailed {
            format: plugin.name.clone(),
            plugin_file: plugin.file_name.clone(),
            path: path.to_path_buf(),
            status: plugin::IMG_STATUS_PLUGIN_LOAD_FAILED,
            status_text: plugin::img_status_text(plugin::IMG_STATUS_PLUGIN_LOAD_FAILED),
            image_state: ImageState::Unknown,
        },
        OtherFmtFileMediaError::EmptyCapacity
        | OtherFmtFileMediaError::UnalignedCapacity { .. } => {
            ImgHostError::InvalidCapacity { size_bytes }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::ImageState;
    use super::find_extension_conflict;
    use super::target_extension;

    #[test]
    fn image_state_decodes_abi_values_and_unknown_falls_back() {
        assert_eq!(ImageState::from_raw(0), ImageState::Unknown);
        assert_eq!(ImageState::from_raw(1), ImageState::Clean);
        assert_eq!(ImageState::from_raw(2), ImageState::Repairable);
        assert_eq!(ImageState::from_raw(3), ImageState::Unrepairable);
        assert_eq!(ImageState::from_raw(99), ImageState::Unknown);
        assert_eq!(ImageState::Repairable.to_string(), "repairable");
    }

    #[test]
    fn target_extension_matches_mkfs_rules() {
        assert_eq!(target_extension("disk.img").as_deref(), Some(".img"));
        assert_eq!(
            target_extension("C:\\dir\\disk.VDI").as_deref(),
            Some(".vdi")
        );
        assert_eq!(target_extension("dir/foo.vdi").as_deref(), Some(".vdi"));
        assert_eq!(target_extension(".vdi").as_deref(), Some(".vdi"));
        assert_eq!(target_extension("dir.vdi/disk").as_deref(), None);
        assert_eq!(target_extension("disk").as_deref(), None);
        assert_eq!(target_extension("disk.").as_deref(), None);
        assert_eq!(target_extension("").as_deref(), None);
    }

    #[test]
    fn extension_conflict_prefers_builtin_raw_and_existing_plugins() {
        let no_existing = |_extension: &str| -> Option<String> { None };
        assert_eq!(
            find_extension_conflict(&[".img".to_string()], no_existing),
            Some((".img".to_string(), "built-in raw".to_string()))
        );
        assert_eq!(
            find_extension_conflict(&[".raw".to_string()], no_existing),
            Some((".raw".to_string(), "built-in raw".to_string()))
        );
        assert_eq!(
            find_extension_conflict(&[".mock".to_string()], |extension| {
                (extension == ".mock").then(|| "yumedisk-img.mock.dll".to_string())
            }),
            Some((".mock".to_string(), "yumedisk-img.mock.dll".to_string()))
        );
        assert_eq!(
            find_extension_conflict(&[".fresh".to_string()], no_existing),
            None
        );
    }
}
