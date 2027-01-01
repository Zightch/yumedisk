use crate::api_error::ApiError;
use crate::backend::config_service;
use crate::state::disk_runtime::MemoryMediaKind;
use host_media::Media;
use host_media::{DenseMemoryMedia, DenseMemoryMediaError, RawFileMediaError, SparseMemoryMedia};
use img_host::{ImgHost, ImgHostError, OpenedDisk};
use std::path::{Component, Path, PathBuf};

pub(crate) const DUPLICATE_FILE_REASON: &str = "文件路径重复";

pub fn create_memory_media(
    memory_kind: MemoryMediaKind,
    capacity_bytes: u64,
) -> Result<std::sync::Arc<dyn Media>, ApiError> {
    match memory_kind {
        MemoryMediaKind::DenseMem => DenseMemoryMedia::new(capacity_bytes)
            .map(|media| std::sync::Arc::new(media) as std::sync::Arc<dyn Media>)
            .map_err(|error| map_dense_memory_media_error(error, capacity_bytes)),
        MemoryMediaKind::SparseMem => {
            Ok(std::sync::Arc::new(SparseMemoryMedia::new(capacity_bytes)))
        }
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
    let opened = open_file_media(img_host, file_path, false, false)?;
    Ok(FileProbe {
        capacity_bytes: opened.size_bytes,
        read_only: opened.read_only,
    })
}

pub fn open_file_media(
    img_host: &ImgHost,
    file_path: &str,
    force_read_only: bool,
    repair: bool,
) -> Result<OpenedDisk, ApiError> {
    img_host
        .open_existing(
            Path::new(file_path),
            force_read_only,
            config_service::query_disk_sector_size_bytes(),
            repair,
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
            ApiError::new(
                "file-format-not-found",
                "未找到匹配的文件格式",
                Some(detail),
            )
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
            image_state,
        } => ApiError::new(
            "file-format-open-failed",
            "无法打开文件盘",
            Some(format!(
                "{} | format={} | plugin={} | status={} ({}) | imageState={}",
                path.display(),
                format,
                plugin_file,
                status,
                status_text,
                image_state
            )),
        )
        .with_image_state(image_state.as_str()),
        ImgHostError::InvalidImage {
            format,
            plugin_file,
            path,
            status,
            status_text,
            image_state,
        } => ApiError::new(
            "invalid-image-file",
            "镜像文件无效",
            Some(format!(
                "{} | format={} | plugin={} | status={} ({}) | imageState={}",
                path.display(),
                format,
                plugin_file,
                status,
                status_text,
                image_state
            )),
        )
        .with_image_state(image_state.as_str()),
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

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn map_img_host_error_preserves_repairable_image_state() {
        let mapped = map_img_host_error(ImgHostError::InvalidImage {
            format: "vdi".to_string(),
            plugin_file: "yumedisk-img.vdi.dll".to_string(),
            path: PathBuf::from("disk.vdi"),
            status: 7,
            status_text: "layout-error",
            image_state: img_host::ImageState::Repairable,
        });
        assert_eq!(mapped.code, "invalid-image-file");
        assert_eq!(mapped.image_state.as_deref(), Some("repairable"));
        assert!(
            mapped
                .detail
                .as_deref()
                .is_some_and(|detail| detail.contains("imageState=repairable"))
        );
    }
}
