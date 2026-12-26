//! Disk creation and creation-policy decisions.

use std::fs::OpenOptions;
use std::path::Path;
use std::path::PathBuf;

use backend_rust::Media;
use host_media::DenseMemoryMedia;
use host_media::DenseMemoryMediaError;
use host_media::SparseMemoryMedia;
use img_host::ImgHost;
use rfd::FileDialog;

use crate::api_error::ApiError;
use crate::backend::config_service;
use crate::backend::persistence_service;
use crate::backend::session_slot::SessionSlot;
use crate::state::client_state::ClientState;
use crate::state::disk_runtime::DiskRuntime;
use crate::state::disk_runtime::DiskRuntimeStatus;
use crate::state::disk_runtime::DiskRuntimeStore;
use crate::state::disk_runtime::MemoryMediaKind;

use super::dto::CreateFileDiskRequest;
use super::dto::CreateMemoryDiskRequest;
use super::dto::CreateNewFileDiskRequest;
use super::dto::MemoryCreatePolicy;
use super::dto::NewNetworkRuntimeSpec;
use super::dto::RequestedMemoryMediaKind;

const MIB_BYTES: u64 = 1024 * 1024;

/// 自动模式选择稠密内存盘的容量上限；超过该容量的自动模式改用稀疏盘。
pub(crate) const MAX_DENSE_MEMORY_BYTES: u64 = 1024 * 1024 * 1024;

pub fn create_memory_disk(
    state: &ClientState,
    request: CreateMemoryDiskRequest,
) -> Result<String, ApiError> {
    create_and_persist(state, |runtime_store| {
        create_memory_disk_in_store(runtime_store, request)
    })
}

pub fn pick_raw_file_path() -> Option<String> {
    FileDialog::new()
        .set_title("选择文件")
        .pick_file()
        .map(|path| path.display().to_string())
}

pub fn pick_new_raw_file_path() -> Option<String> {
    FileDialog::new()
        .set_title("选择新文件位置")
        .save_file()
        .map(|path| path.display().to_string())
}

pub fn create_file_disk(
    state: &ClientState,
    request: CreateFileDiskRequest,
) -> Result<String, ApiError> {
    create_and_persist(state, |runtime_store| {
        create_file_disk_in_store(runtime_store, &state.img_host, request)
    })
}

pub fn create_new_file_disk(
    state: &ClientState,
    request: CreateNewFileDiskRequest,
) -> Result<String, ApiError> {
    create_and_persist(state, |runtime_store| {
        create_new_file_disk_in_store(runtime_store, &state.img_host, request)
    })
}

pub fn resolve_memory_create_policy(
    requested_kind: RequestedMemoryMediaKind,
    capacity_mib: u64,
) -> MemoryCreatePolicy {
    let capacity_bytes = capacity_mib.saturating_mul(MIB_BYTES);
    let resolved_memory_kind = resolve_memory_kind(requested_kind, capacity_bytes);
    MemoryCreatePolicy {
        resolved_memory_kind,
        dense_warning: resolved_memory_kind == MemoryMediaKind::DenseMem
            && capacity_bytes > MAX_DENSE_MEMORY_BYTES,
        max_dense_memory_bytes: MAX_DENSE_MEMORY_BYTES,
    }
}

/// 草稿提交和导入确认共用的运行时建立入口：插入后持久化，失败时回滚本轮插入。
pub fn commit_network_runtimes(
    backend: &SessionSlot,
    runtime_store: &mut DiskRuntimeStore,
    specs: Vec<NewNetworkRuntimeSpec>,
) -> Result<Vec<String>, ApiError> {
    let mut local_disk_ids = Vec::with_capacity(specs.len());
    for spec in specs {
        let local_disk_id = runtime_store.allocate_local_disk_id();
        runtime_store.insert_runtime(build_network_runtime(&local_disk_id, spec));
        local_disk_ids.push(local_disk_id);
    }

    if let Err(error) = persistence_service::save_client_state(backend, runtime_store) {
        for local_disk_id in local_disk_ids.iter().rev() {
            let _ = runtime_store.remove_runtime(local_disk_id);
        }
        return Err(error);
    }

    Ok(local_disk_ids)
}

/// 提交成功后复核失败时，撤销本轮已经持久化的网络盘运行时。
pub fn remove_network_runtimes_and_persist(
    backend: &SessionSlot,
    runtime_store: &mut DiskRuntimeStore,
    local_disk_ids: &[String],
) {
    for local_disk_id in local_disk_ids.iter().rev() {
        let _ = runtime_store.remove_runtime(local_disk_id);
    }
    let _ = persistence_service::save_client_state(backend, runtime_store);
}

fn create_and_persist(
    state: &ClientState,
    create: impl FnOnce(&mut DiskRuntimeStore) -> Result<String, ApiError>,
) -> Result<String, ApiError> {
    let mut disk_catalog = state
        .disk_catalog
        .lock()
        .expect("disk catalog mutex should not be poisoned");
    super::reconcile::reconcile_locked(state, &mut disk_catalog);

    let local_disk_id = create(disk_catalog.runtime_store_mut())?;
    if let Err(error) =
        persistence_service::save_client_state(&state.backend, disk_catalog.runtime_store_mut())
    {
        let _ = disk_catalog.remove_runtime(&local_disk_id);
        return Err(error);
    }
    Ok(local_disk_id)
}

fn create_memory_disk_in_store(
    runtime_store: &mut DiskRuntimeStore,
    request: CreateMemoryDiskRequest,
) -> Result<String, ApiError> {
    let disk_name = request.disk_name.trim();
    if disk_name.is_empty() {
        return Err(ApiError::new("invalid-disk-name", "磁盘名称不能为空", None));
    }

    if request.capacity_mib == 0 {
        return Err(ApiError::new(
            "invalid-disk-capacity",
            "容量必须是大于 0 的 MiB 整数",
            None,
        ));
    }

    let capacity_bytes = request.capacity_mib.checked_mul(MIB_BYTES).ok_or_else(|| {
        ApiError::new(
            "invalid-disk-capacity",
            "容量必须是大于 0 的 MiB 整数",
            None,
        )
    })?;

    let memory_kind = resolve_memory_kind(request.requested_memory_kind, capacity_bytes);
    let media = create_memory_media(memory_kind, capacity_bytes)?;
    let local_disk_id = runtime_store.allocate_local_disk_id();

    runtime_store.insert_runtime(DiskRuntime::new_memory(
        local_disk_id.clone(),
        disk_name.to_string(),
        request.auto_mount,
        false,
        memory_kind,
        capacity_bytes,
        media,
    ));

    Ok(local_disk_id)
}

pub(super) fn create_file_disk_in_store(
    runtime_store: &mut DiskRuntimeStore,
    img_host: &ImgHost,
    request: CreateFileDiskRequest,
) -> Result<String, ApiError> {
    let disk_name = request.disk_name.trim();
    if disk_name.is_empty() {
        return Err(ApiError::new("invalid-disk-name", "磁盘名称不能为空", None));
    }

    let file_path = request.file_path.trim();
    if file_path.is_empty() {
        return Err(ApiError::new("invalid-file-path", "文件路径不能为空", None));
    }

    ensure_unique_file_path(runtime_store, file_path)?;

    let opened = img_host
        .open_existing(
            Path::new(file_path),
            false,
            config_service::query_disk_sector_size_bytes(),
        )
        .map_err(persistence_service::map_img_host_error)?;
    let capacity_bytes = opened.size_bytes;
    let source_read_only = opened.read_only;
    drop(opened);

    let local_disk_id = runtime_store.allocate_local_disk_id();
    let runtime = DiskRuntime::new_file(
        local_disk_id.clone(),
        disk_name.to_string(),
        request.auto_mount,
        request.configured_read_only,
        file_path.to_string(),
        capacity_bytes,
        source_read_only,
        DiskRuntimeStatus::Unmounted,
        None,
    );

    runtime_store.insert_runtime(runtime);
    Ok(local_disk_id)
}

pub(super) fn create_new_file_disk_in_store(
    runtime_store: &mut DiskRuntimeStore,
    img_host: &ImgHost,
    request: CreateNewFileDiskRequest,
) -> Result<String, ApiError> {
    let disk_name = request.disk_name.trim();
    if disk_name.is_empty() {
        return Err(ApiError::new("invalid-disk-name", "磁盘名称不能为空", None));
    }

    let file_path = request.file_path.trim();
    if file_path.is_empty() {
        return Err(ApiError::new("invalid-file-path", "文件路径不能为空", None));
    }

    ensure_unique_file_path(runtime_store, file_path)?;

    if request.capacity_mib == 0 {
        return Err(ApiError::new(
            "invalid-disk-capacity",
            "容量必须是大于 0 的 MiB 整数",
            None,
        ));
    }

    let requested_format = request.file_format.trim().to_ascii_lowercase();
    if requested_format.is_empty() {
        return Err(ApiError::new("invalid-file-format", "文件格式不能为空", None));
    }
    if !img_host
        .formats()
        .iter()
        .any(|format| format.name == requested_format)
    {
        return Err(ApiError::new(
            "file-format-not-found",
            "文件格式未加载",
            Some(format!("format={requested_format}")),
        ));
    }

    let file_path_buf = PathBuf::from(file_path);
    match img_host.format_for_path(&file_path_buf) {
        Ok(detected) if detected == requested_format => {}
        Ok(detected) => {
            return Err(ApiError::new(
                "file-format-mismatch",
                "文件扩展名与所选格式不匹配",
                Some(format!(
                    "format={requested_format} | detected={detected} | path={file_path}"
                )),
            ));
        }
        Err(error) => {
            return Err(ApiError::new(
                "file-format-mismatch",
                "文件扩展名与所选格式不匹配",
                Some(format!(
                    "format={requested_format} | path={file_path} | {error}"
                )),
            ));
        }
    }

    let capacity_bytes = request.capacity_mib.checked_mul(MIB_BYTES).ok_or_else(|| {
        ApiError::new(
            "invalid-disk-capacity",
            "容量必须是大于 0 的 MiB 整数",
            None,
        )
    })?;

    let parent_path = file_path_buf.parent().ok_or_else(|| {
        ApiError::new(
            "invalid-file-path",
            "文件路径必须包含父目录",
            Some(file_path.to_string()),
        )
    })?;

    if !parent_path.is_dir() {
        return Err(ApiError::new(
            "invalid-file-path",
            "目标目录不存在",
            Some(parent_path.display().to_string()),
        ));
    }

    if file_path_buf.exists() {
        return Err(ApiError::new(
            "file-already-exists",
            "目标文件已存在",
            Some(file_path.to_string()),
        ));
    }

    if requested_format == "raw" {
        create_raw_file(&file_path_buf, capacity_bytes)?;
    } else {
        let opened = match img_host.create_new_plugin(
            &requested_format,
            &file_path_buf,
            capacity_bytes,
            config_service::query_disk_sector_size_bytes(),
        ) {
            Ok(opened) => opened,
            Err(error) => {
                let _ = std::fs::remove_file(&file_path_buf);
                return Err(persistence_service::map_img_host_error(error));
            }
        };
        drop(opened);
    }

    match create_file_disk_in_store(
        runtime_store,
        img_host,
        CreateFileDiskRequest {
            disk_name: request.disk_name,
            file_path: request.file_path,
            auto_mount: request.auto_mount,
            configured_read_only: false,
        },
    ) {
        Ok(local_disk_id) => Ok(local_disk_id),
        Err(error) => {
            let _ = std::fs::remove_file(&file_path_buf);
            Err(error)
        }
    }
}

fn ensure_unique_file_path(
    runtime_store: &DiskRuntimeStore,
    file_path: &str,
) -> Result<(), ApiError> {
    let normalized_candidate = persistence_service::normalize_full_file_path(file_path)?;

    for runtime in runtime_store.runtimes() {
        let Some(existing_file_path) = runtime.file_path() else {
            continue;
        };
        let Ok(normalized_existing) =
            persistence_service::normalize_full_file_path(existing_file_path)
        else {
            continue;
        };

        if normalized_existing == normalized_candidate {
            return Err(ApiError::new(
                "file-disk-duplicate",
                persistence_service::DUPLICATE_FILE_REASON,
                Some(existing_file_path.to_string()),
            ));
        }
    }

    Ok(())
}

pub(super) fn resolve_memory_kind(
    requested_kind: RequestedMemoryMediaKind,
    capacity_bytes: u64,
) -> MemoryMediaKind {
    match requested_kind {
        RequestedMemoryMediaKind::DenseMem => MemoryMediaKind::DenseMem,
        RequestedMemoryMediaKind::SparseMem => MemoryMediaKind::SparseMem,
        RequestedMemoryMediaKind::Auto => {
            if capacity_bytes <= MAX_DENSE_MEMORY_BYTES {
                MemoryMediaKind::DenseMem
            } else {
                MemoryMediaKind::SparseMem
            }
        }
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

pub(super) fn map_dense_memory_media_error(
    error: DenseMemoryMediaError,
    capacity_bytes: u64,
) -> ApiError {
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

fn create_raw_file(file_path: &PathBuf, capacity_bytes: u64) -> Result<(), ApiError> {
    let file = OpenOptions::new()
        .write(true)
        .create_new(true)
        .open(file_path)
        .map_err(|io_error| {
            ApiError::new(
                "create-file-open-failed",
                "创建目标文件失败",
                Some(format!("{} | {}", file_path.display(), io_error)),
            )
        })?;

    file.set_len(capacity_bytes).map_err(|io_error| {
        ApiError::new(
            "create-file-size-failed",
            "设置目标文件大小失败",
            Some(format!("{} | {}", file_path.display(), io_error)),
        )
    })
}

fn build_network_runtime(local_disk_id: &str, spec: NewNetworkRuntimeSpec) -> DiskRuntime {
    let mut runtime = DiskRuntime::new_network(
        local_disk_id.to_string(),
        spec.disk_name,
        false,
        spec.server_url,
        spec.remote_disk_id,
        spec.auth_material,
        spec.metadata.disk_size_bytes,
        false,
        false,
        false,
        spec.metadata.read_only,
    );
    runtime.set_network_unmounted(spec.metadata.disk_size_bytes, spec.metadata.read_only);
    runtime
}
