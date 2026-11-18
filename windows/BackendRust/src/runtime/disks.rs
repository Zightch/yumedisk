use std::ffi::c_void;
use std::sync::{Arc, RwLock};

use crate::appkernel;
use crate::config;
use crate::media::Media;
use crate::types;

use super::BackendContext;
use super::callbacks::AK_DISK_OPS;
use super::format::{
    format_status_hex, lifecycle_to_text, make_empty_disk_state, read_only_to_text,
};
use super::model::DiskRuntime;
use super::staging::wait_for_media_instance;

impl BackendContext {
    pub(super) fn snapshot_disk_runtimes(&self) -> Vec<Arc<RwLock<DiskRuntime>>> {
        self.inner
            .disk_runtimes
            .lock()
            .expect("disk map poisoned")
            .values()
            .cloned()
            .collect()
    }

    pub(super) fn find_disk_runtime(&self, target_id: u32) -> Option<Arc<RwLock<DiskRuntime>>> {
        self.inner
            .disk_runtimes
            .lock()
            .expect("disk map poisoned")
            .get(&target_id)
            .cloned()
    }

    pub(super) fn insert_disk_runtime(&self, disk_runtime: Arc<RwLock<DiskRuntime>>) {
        let target_id = disk_runtime
            .read()
            .expect("disk runtime poisoned")
            .metadata
            .target_id;
        self.inner
            .disk_runtimes
            .lock()
            .expect("disk map poisoned")
            .insert(target_id, disk_runtime);
    }

    pub(super) fn erase_disk_runtime(&self, target_id: u32) {
        self.inner
            .disk_runtimes
            .lock()
            .expect("disk map poisoned")
            .remove(&target_id);
    }

    pub(super) fn disk_runtime_exists(&self, target_id: u32) -> bool {
        self.inner
            .disk_runtimes
            .lock()
            .expect("disk map poisoned")
            .contains_key(&target_id)
    }

    pub(super) fn make_managed_disk_snapshot(
        &self,
        disk_runtime: &Arc<RwLock<DiskRuntime>>,
    ) -> types::ManagedDiskSnapshot {
        let runtime = disk_runtime.read().expect("disk runtime poisoned");
        let pending_write_fragments = *runtime
            .backlog
            .pending
            .lock()
            .expect("staging backlog poisoned");
        let mut snapshot = types::ManagedDiskSnapshot {
            target_id: runtime.metadata.target_id,
            disk_size_bytes: runtime.metadata.disk_size_bytes,
            sector_size: runtime.metadata.sector_size,
            read_only: runtime.metadata.read_only,
            cache_busy: runtime
                .media
                .instance
                .as_ref()
                .is_some_and(|media| media.cache_busy()),
            pending_write_fragments: u32::try_from(pending_write_fragments).unwrap_or(u32::MAX),
            last_write_activity_ms: runtime
                .last_write_activity_ms
                .load(std::sync::atomic::Ordering::Relaxed),
            lifecycle_text: String::from("unknown"),
            online: false,
        };

        if runtime.lifecycle.handle != 0 {
            let mut disk_state = make_empty_disk_state();
            // SAFETY: valid AppKernel handle while runtime exists.
            let status = unsafe {
                appkernel::AkQueryDiskState(
                    runtime.lifecycle.handle as *mut appkernel::AkDisk,
                    &mut disk_state,
                )
            };
            if status == appkernel::AK_STATUS_SUCCESS {
                snapshot.online =
                    matches!(disk_state.lifecycle, appkernel::AkLifecycleState::Running);
                snapshot.lifecycle_text = lifecycle_to_text(disk_state.lifecycle).to_string();
            }
        }

        snapshot
    }

    pub(super) fn discard_all_disk_runtime_state(&self) {
        let runtime_list = self.snapshot_disk_runtimes();
        for disk_runtime in runtime_list {
            let mut runtime = disk_runtime.write().expect("disk runtime poisoned");
            runtime.lifecycle.handle = 0;
            runtime.staging.clear_locked();
            runtime.media.instance = None;
        }
        self.inner
            .disk_runtimes
            .lock()
            .expect("disk map poisoned")
            .clear();
        self.inner
            .disk_responses
            .lock()
            .expect("disk_responses poisoned")
            .clear();
        self.inner
            .disk_events
            .lock()
            .expect("disk_events poisoned")
            .clear();
        self.inner
            .session_notices
            .lock()
            .expect("session_notices poisoned")
            .clear();
    }

    pub fn find_first_free_target(&self) -> u32 {
        let disk_runtimes = self.inner.disk_runtimes.lock().expect("disk map poisoned");
        for target_id in types::YUMEDISK_MIN_TARGET_ID..=types::YUMEDISK_MAX_USABLE_TARGET_ID {
            if !disk_runtimes.contains_key(&target_id) {
                return target_id;
            }
        }
        types::YUMEDISK_MAX_TARGETS
    }

    pub fn try_create_managed_disk(
        &self,
        mut disk_config: types::DiskConfig,
        media: Box<dyn Media>,
        out_error_text: Option<&mut String>,
    ) -> Result<u32, Box<dyn Media>> {
        let session = *self.inner.session.lock().expect("session poisoned");
        if session == 0 {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = String::from("session-not-open");
            }
            return Err(media);
        }

        if disk_config.target_id == types::YUMEDISK_MAX_TARGETS {
            disk_config.target_id = self.find_first_free_target();
            if disk_config.target_id >= types::YUMEDISK_MAX_TARGETS {
                if let Some(out_error_text) = out_error_text {
                    *out_error_text = String::from("no-free-target");
                }
                return Err(media);
            }
        }

        if let Err(error) = config::validate_create_disk_inputs(&disk_config, Some(media.as_ref()))
        {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = String::from(error.as_code());
            }
            return Err(media);
        }

        if self.disk_runtime_exists(disk_config.target_id) {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = String::from("target-already-exists");
            }
            return Err(media);
        }

        let media_section = media.shared_memory_handle().unwrap_or(0);
        let runtime = Arc::new(RwLock::new(DiskRuntime::new(
            Arc::clone(&self.inner),
            &disk_config,
        )));
        {
            let mut runtime_guard = runtime.write().expect("disk runtime poisoned");
            runtime_guard.media.instance = Some(media);
        }

        self.insert_disk_runtime(Arc::clone(&runtime));

        let params = config::build_ak_disk_params(&disk_config, media_section);
        let mut handle = core::ptr::null_mut();
        // SAFETY: valid session, media ops and runtime context.
        let status = unsafe {
            appkernel::AkCreateDisk(
                session as *mut appkernel::AkSession,
                &params,
                &AK_DISK_OPS,
                Arc::as_ptr(&runtime) as *mut c_void,
                &mut handle,
            )
        };
        if status != appkernel::AK_STATUS_SUCCESS {
            self.erase_disk_runtime(disk_config.target_id);
            let media = {
                let mut runtime_guard = runtime.write().expect("disk runtime poisoned");
                runtime_guard.staging.clear_locked();
                runtime_guard
                    .media
                    .instance
                    .take()
                    .expect("runtime media should exist on create failure")
            };
            if let Some(out_error_text) = out_error_text {
                *out_error_text = format_status_hex(status);
            }
            self.append_log(format!(
                "[backend] create failed, target={}, status={}",
                disk_config.target_id,
                format_status_hex(status)
            ));
            return Err(media);
        }

        {
            let mut runtime_guard = runtime.write().expect("disk runtime poisoned");
            runtime_guard.lifecycle.handle = handle as usize;
        }

        let runtime_guard = runtime.read().expect("disk runtime poisoned");
        self.append_log(format!(
            "[backend] created target={}, diskBytes={}, readOnly={}, queueDepth={}, writeSlotBytes={}, readSplitBytes={}, readWorkerCount={}, writeWorkerCount={}, ackBatchMaxRanges={}",
            disk_config.target_id,
            runtime_guard.metadata.disk_size_bytes,
            read_only_to_text(runtime_guard.metadata.read_only),
            runtime_guard.queue_config.queue_depth,
            runtime_guard.queue_config.write_slot_bytes,
            runtime_guard.queue_config.read_split_bytes,
            runtime_guard.queue_config.read_worker_count,
            runtime_guard.queue_config.write_worker_count,
            runtime_guard.queue_config.ack_batch_max_ranges
        ));
        drop(runtime_guard);

        Ok(disk_config.target_id)
    }

    pub fn create_managed_disk(
        &self,
        disk_config: types::DiskConfig,
        media: Box<dyn Media>,
        out_error_text: Option<&mut String>,
    ) -> bool {
        self.try_create_managed_disk(disk_config, media, out_error_text)
            .is_ok()
    }

    pub fn notify_managed_disk_data_changed(
        &self,
        target_id: u32,
        out_error_text: Option<&mut String>,
    ) -> bool {
        self.notify_managed_disk_data_changed_with(
            target_id,
            out_error_text,
            |disk, out_state| {
                // SAFETY: validated by BackendContext runtime lookup and handle checks.
                unsafe { appkernel::AkQueryDiskState(disk, out_state) }
            },
            |disk| {
                // SAFETY: validated by BackendContext runtime lookup and handle checks.
                unsafe { appkernel::AkNotifyDiskDataChanged(disk) }
            },
        )
    }

    /// Give up the media's uncommitted data before the target is removed.
    /// A network media uses this to abort in-flight I/O so stopping the
    /// AppKernel workers cannot block on a dead or slow link.
    pub fn discard_managed_disk_pending(&self, target_id: u32) -> bool {
        let Some(runtime) = self.find_disk_runtime(target_id) else {
            return false;
        };
        let guard = runtime.read().expect("disk runtime poisoned");
        let Some(media) = guard.media.instance.as_ref() else {
            return false;
        };
        media.discard_pending();
        true
    }

    pub fn remove_managed_disk_with_media(
        &self,
        target_id: u32,
        out_error_text: Option<&mut String>,
    ) -> Option<Box<dyn Media>> {
        let session = *self.inner.session.lock().expect("session poisoned");
        if session == 0 {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = String::from("session-not-open");
            }
            return None;
        }

        let Some(runtime) = self.find_disk_runtime(target_id) else {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = String::from("target-not-found");
            }
            return None;
        };

        let handle = runtime
            .read()
            .expect("disk runtime poisoned")
            .lifecycle
            .handle;
        if handle != 0 {
            // SAFETY: valid disk handle.
            let status = unsafe { appkernel::AkRemoveDisk(handle as *mut appkernel::AkDisk) };
            if status != appkernel::AK_STATUS_SUCCESS {
                if let Some(out_error_text) = out_error_text {
                    *out_error_text = format_status_hex(status);
                }
                self.append_log(format!(
                    "[backend] remove failed, target={}, status={}",
                    target_id,
                    format_status_hex(status)
                ));
                return None;
            }
        }

        wait_for_media_instance(runtime.as_ref());
        let media = {
            let mut runtime_guard = runtime.write().expect("disk runtime poisoned");
            runtime_guard.lifecycle.handle = 0;
            runtime_guard.staging.clear_locked();
            runtime_guard.media.instance.take()
        };
        self.erase_disk_runtime(target_id);

        let Some(media) = media else {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = String::from("media-not-available");
            }
            self.append_log(format!(
                "[backend] remove failed, target={}, media-not-available",
                target_id
            ));
            return None;
        };

        self.append_log(format!("[backend] removed target={}", target_id));
        Some(media)
    }

    pub fn detach_managed_disk_with_media(
        &self,
        target_id: u32,
        out_error_text: Option<&mut String>,
    ) -> Option<Box<dyn Media>> {
        let session = *self.inner.session.lock().expect("session poisoned");
        if session == 0 {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = String::from("session-not-open");
            }
            return None;
        }

        let Some(runtime) = self.find_disk_runtime(target_id) else {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = String::from("target-not-found");
            }
            return None;
        };

        let handle = runtime
            .read()
            .expect("disk runtime poisoned")
            .lifecycle
            .handle;
        if handle != 0 {
            // SAFETY: valid disk handle.
            let status = unsafe { appkernel::AkDetachDisk(handle as *mut appkernel::AkDisk) };
            if status != appkernel::AK_STATUS_SUCCESS {
                if let Some(out_error_text) = out_error_text {
                    *out_error_text = format_status_hex(status);
                }
                self.append_log(format!(
                    "[backend] detach failed, target={}, status={}",
                    target_id,
                    format_status_hex(status)
                ));
                return None;
            }
        }

        wait_for_media_instance(runtime.as_ref());
        let media = {
            let mut runtime_guard = runtime.write().expect("disk runtime poisoned");
            runtime_guard.lifecycle.handle = 0;
            runtime_guard.staging.clear_locked();
            runtime_guard.media.instance.take()
        };
        self.erase_disk_runtime(target_id);

        let Some(media) = media else {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = String::from("media-not-available");
            }
            self.append_log(format!(
                "[backend] detach failed, target={}, media-not-available",
                target_id
            ));
            return None;
        };

        self.append_log(format!("[backend] detached target={}", target_id));
        Some(media)
    }

    pub fn remove_managed_disk(&self, target_id: u32, out_error_text: Option<&mut String>) -> bool {
        self.remove_managed_disk_with_media(target_id, out_error_text)
            .is_some()
    }

    pub fn remove_all_managed_disks(&self) -> bool {
        self.remove_all_managed_disks_internal(false)
    }

    pub(super) fn remove_all_managed_disks_internal(&self, closing: bool) -> bool {
        let runtime_list = self.snapshot_disk_runtimes();
        let session = *self.inner.session.lock().expect("session poisoned");
        let mut removed_target_ids = Vec::new();
        let mut ok = true;

        for runtime in runtime_list {
            let target_id = runtime
                .read()
                .expect("disk runtime poisoned")
                .metadata
                .target_id;
            let handle = runtime
                .read()
                .expect("disk runtime poisoned")
                .lifecycle
                .handle;

            if handle != 0 && session != 0 {
                // SAFETY: valid disk handle.
                let status = unsafe { appkernel::AkRemoveDisk(handle as *mut appkernel::AkDisk) };
                if status != appkernel::AK_STATUS_SUCCESS {
                    self.append_log(format!("[backend] remove all failed, target={}", target_id));
                    ok = false;
                    if !closing {
                        continue;
                    }
                } else {
                    runtime
                        .write()
                        .expect("disk runtime poisoned")
                        .lifecycle
                        .handle = 0;
                }
            }

            {
                let mut runtime_guard = runtime.write().expect("disk runtime poisoned");
                runtime_guard.staging.clear_locked();
                runtime_guard.media.instance = None;
            }
            removed_target_ids.push(target_id);
        }

        let mut disk_runtimes = self.inner.disk_runtimes.lock().expect("disk map poisoned");
        for target_id in removed_target_ids {
            disk_runtimes.remove(&target_id);
        }

        self.append_log("[backend] removedAll=true".to_string());
        ok || closing
    }

    pub(super) fn notify_managed_disk_data_changed_with<QueryDiskStateFn, NotifyDiskDataChangedFn>(
        &self,
        target_id: u32,
        out_error_text: Option<&mut String>,
        mut query_disk_state_fn: QueryDiskStateFn,
        mut notify_disk_data_changed_fn: NotifyDiskDataChangedFn,
    ) -> bool
    where
        QueryDiskStateFn:
            FnMut(*mut appkernel::AkDisk, &mut appkernel::AkDiskState) -> appkernel::AkStatus,
        NotifyDiskDataChangedFn: FnMut(*mut appkernel::AkDisk) -> appkernel::AkStatus,
    {
        let session = *self.inner.session.lock().expect("session poisoned");
        if session == 0 {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = String::from("session-not-open");
            }
            return false;
        }

        let Some(runtime) = self.find_disk_runtime(target_id) else {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = String::from("target-not-found");
            }
            return false;
        };

        let runtime_guard = runtime.read().expect("disk runtime poisoned");
        if runtime_guard.lifecycle.handle == 0 {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = String::from("disk-handle-not-ready");
            }
            return false;
        }
        let disk = runtime_guard.lifecycle.handle as *mut appkernel::AkDisk;

        let mut disk_state = make_empty_disk_state();
        let query_status = query_disk_state_fn(disk, &mut disk_state);
        if query_status != appkernel::AK_STATUS_SUCCESS {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = format!(
                    "query-disk-state-failed({})",
                    format_status_hex(query_status)
                );
            }
            self.append_log(format!(
                "[backend] query disk state before notify failed, target={}, status={}",
                target_id,
                format_status_hex(query_status)
            ));
            return false;
        }

        if !matches!(disk_state.lifecycle, appkernel::AkLifecycleState::Running) {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = format!(
                    "disk-not-running({})",
                    lifecycle_to_text(disk_state.lifecycle)
                );
            }
            self.append_log(format!(
                "[backend] notify data changed rejected, target={}, lifecycle={}",
                target_id,
                lifecycle_to_text(disk_state.lifecycle)
            ));
            return false;
        }

        let status = notify_disk_data_changed_fn(disk);
        if status != appkernel::AK_STATUS_SUCCESS {
            if let Some(out_error_text) = out_error_text {
                *out_error_text =
                    format!("notify-data-changed-failed({})", format_status_hex(status));
            }
            self.append_log(format!(
                "[backend] notify data changed failed, target={}, status={}",
                target_id,
                format_status_hex(status)
            ));
            return false;
        }

        self.append_log(format!(
            "[backend] notify data changed, target={}",
            target_id
        ));
        true
    }
}
