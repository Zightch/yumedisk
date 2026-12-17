use std::ffi::c_void;
use std::sync::{Arc, RwLock};

use crate::appkernel;
use crate::config;
use crate::media::{Media, SharedMedia};
use crate::staging::StagedWriteRecord;
use crate::types;

use super::BackendContext;
use super::callbacks::AK_DISK_OPS;
use super::format::{
    format_status_hex, lifecycle_to_text, make_empty_disk_state, read_only_to_text,
};
use super::model::DiskRuntime;
use super::staging::{
    release_backlog_locked, wait_for_direct_write_targets, wait_for_media_instance,
};

/// 拆除一块盘时对 staging 里“已 ack、未提交”记录的处理方式。只有用户
/// 明确确认丢弃未同步数据的网络盘冷拔用 `Discard`；其余拆除路径一律
/// `Adopt`，记录交给介质自己的缓冲，不静默丢弃。
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum StagingDisposition {
    Adopt,
    Discard,
}

/// 拆除操作的真实失败。拆除的结果是三态：
///
/// - `Ok(Some(media))`：本次调用完成了拆除，并把介质交还给调用方；
/// - `Ok(None)`：目标已经不存在、已经被别的调用者拆掉，或介质已经被接管
///   走；调用方按成功/no-op 处理；
/// - `Err(RemoveError)`：会话/建盘窗口/handle/`AkRemoveDisk` 等真实失败。
///
/// 介质释放路径（等待接管和直写归还）没有超时，所以这里不会出现
/// “等待超时”之类的错误变体。
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum RemoveError {
    SessionNotOpen,
    SessionClosing,
    DiskCreating,
    DiskHandleNotReady,
    RemoveFailed(appkernel::AkStatus),
}

impl RemoveError {
    /// 稳定的用户可见错误码。`RemoveFailed` 带 `AkRemoveDisk` 的十六进制
    /// 状态，其余与既有文本保持一致。
    pub fn as_code(&self) -> String {
        match self {
            Self::SessionNotOpen => String::from("session-not-open"),
            Self::SessionClosing => String::from("session-closing"),
            Self::DiskCreating => String::from("disk-creating"),
            Self::DiskHandleNotReady => String::from("disk-handle-not-ready"),
            Self::RemoveFailed(status) => {
                format!("remove-failed({})", format_status_hex(*status))
            }
        }
    }
}

impl std::fmt::Display for RemoveError {
    fn fmt(&self, formatter: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        formatter.write_str(&self.as_code())
    }
}

impl std::error::Error for RemoveError {}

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

    pub(super) fn find_disk_runtime(&self, device_id: u32) -> Option<Arc<RwLock<DiskRuntime>>> {
        self.inner
            .disk_runtimes
            .lock()
            .expect("disk map poisoned")
            .get(&device_id)
            .cloned()
    }

    #[cfg(test)]
    pub(super) fn insert_disk_runtime(&self, disk_runtime: Arc<RwLock<DiskRuntime>>) {
        let device_id = disk_runtime
            .read()
            .expect("disk runtime poisoned")
            .metadata
            .device_id;
        self.inner
            .disk_runtimes
            .lock()
            .expect("disk map poisoned")
            .insert(device_id, disk_runtime);
    }

    #[cfg(test)]
    pub(super) fn disk_runtime_exists(&self, device_id: u32) -> bool {
        self.inner
            .disk_runtimes
            .lock()
            .expect("disk map poisoned")
            .contains_key(&device_id)
    }

    /// 按 Arc 身份摘除：devid 可能已经被新的 runtime 复用，只有当前登记的
    /// 仍然是调用者拆的那一个时才删除。
    pub(super) fn erase_disk_runtime_if_same(
        &self,
        device_id: u32,
        runtime: &Arc<RwLock<DiskRuntime>>,
    ) {
        let mut disk_runtimes = self.inner.disk_runtimes.lock().expect("disk map poisoned");
        if disk_runtimes
            .get(&device_id)
            .is_some_and(|registered| Arc::ptr_eq(registered, runtime))
        {
            disk_runtimes.remove(&device_id);
        }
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
            device_id: runtime.metadata.device_id,
            disk_handle: runtime.lifecycle.handle as appkernel::AkDiskHandle,
            disk_size_bytes: runtime.metadata.disk_size_bytes,
            sector_size: runtime.metadata.sector_size,
            read_only: runtime.metadata.read_only,
            cache_busy: runtime
                .media
                .instance
                .as_ref()
                .is_some_and(|media| media.cache_busy()),
            pending_write_fragments: u32::try_from(pending_write_fragments).unwrap_or(u32::MAX),
            lifecycle_text: String::from("unknown"),
            online: false,
        };

        if runtime.lifecycle.creating {
            snapshot.lifecycle_text = String::from("creating");
        } else if runtime.lifecycle.handle != 0 && !runtime.lifecycle.removing {
            let mut disk_state = make_empty_disk_state();
            // SAFETY: valid AppKernel handle while runtime exists.
            let status = unsafe {
                appkernel::AkQueryDiskState(
                    runtime.lifecycle.handle as appkernel::AkDiskHandle,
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

    pub(super) fn discard_pending_stops_for_close(&self) {
        let stops: Vec<PendingStop> = {
            let mut stops = self
                .inner
                .pending_stops
                .lock()
                .expect("pending stops poisoned");
            std::mem::take(&mut *stops)
                .into_iter()
                .map(|(_, stop)| stop)
                .collect()
        };
        for stop in stops {
            stop.pending.restore_for_discard(self);
        }
    }

    pub(super) fn discard_all_disk_runtime_state(&self) {
        self.discard_pending_stops_for_close();
        let runtime_list = self.snapshot_disk_runtimes();
        for disk_runtime in runtime_list {
            {
                let mut runtime = disk_runtime.write().expect("disk runtime poisoned");
                runtime.lifecycle.handle = 0;
            }
            /* 媒体析构必须在盘锁外：NetworkMedia 的 Drop 要排空接管队列和
               cache，单盘最长可等十秒。关闭口径是 Discard：这张表正常情况下
               已经被 `remove_all_managed_disks_internal` 清空，这里只兜住
               关闭期间新出现的 runtime。 */
            let media = self.release_disk_media(&disk_runtime, StagingDisposition::Discard);
            drop(media);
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

    pub fn find_first_free_device_id(&self) -> Option<u32> {
        let disk_runtimes = self.inner.disk_runtimes.lock().expect("disk map poisoned");
        Self::next_free_device_id_locked(&disk_runtimes)
    }

    /// Smallest free devid starting at 1. Explicitly assigned ids may be 0 or
    /// larger than any earlier limit. `None` only covers u32 exhaustion.
    /// Caller holds the disk_runtimes lock.
    fn next_free_device_id_locked(
        disk_runtimes: &std::collections::BTreeMap<u32, Arc<RwLock<DiskRuntime>>>,
    ) -> Option<u32> {
        let mut device_id = 1u32;
        loop {
            if !disk_runtimes.contains_key(&device_id) {
                return Some(device_id);
            }
            device_id = device_id.checked_add(1)?;
        }
    }

    pub fn try_create_managed_disk(
        &self,
        mut disk_config: types::DiskConfig,
        media: Box<dyn Media>,
        out_error_text: Option<&mut String>,
    ) -> Result<u32, Box<dyn Media>> {
        /* 与受控关闭串行：建盘从选 devid 到 `AkCreateDisk` 完成都持有这把
           门，close 在置 closing 之后、快照盘表之前取同一把门。这样 close
           不会看到“已插表但还没有 handle”的 runtime，也不会在 sweep 之后又
           让建盘把 devid 建回来。 */
        let _create_guard = self
            .inner
            .create_gate
            .lock()
            .expect("create gate poisoned");

        /* session 和 closing 必须在门内读取，不能先读 session 再取门：
           close 会在门外先置 closing、再取门，关闭完成时把旧 session 清零；
           之后 open 又可能安装一个新 session。门外拿到的旧指针在门内可能
           已经被 `AkClose` 释放，`AkCreateDisk` 就会用到悬空 session。
           门内读到的值才与 close 的拆除/重置顺序一致，`AkCreateDisk` 必须
           使用这里的值。 */
        let session = *self.inner.session.lock().expect("session poisoned");
        if session == 0 {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = String::from("session-not-open");
            }
            return Err(media);
        }

        if self.inner.closing.load(std::sync::atomic::Ordering::Acquire) {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = String::from("session-closing");
            }
            return Err(media);
        }

        if let Err(error) = config::validate_create_disk_inputs(&disk_config, Some(media.as_ref()))
        {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = String::from(error.as_code());
            }
            return Err(media);
        }

        /* 选 devid、存在检查和插表必须在同一把 map 锁内完成。否则两个并发
           建盘可能选中同一个 devid，失败方再按 device_id 反向删除，就会把
           成功方的 runtime 一起删掉。 */
        let media_section = media.media_section_handle().unwrap_or(0);
        let direct_write_capable = crate::media::exposes_direct_write_target(media.as_ref());
        let (device_id, runtime) = {
            let mut disk_runtimes = self
                .inner
                .disk_runtimes
                .lock()
                .expect("disk map poisoned");

            let device_id = match disk_config.device_id {
                Some(device_id) => device_id,
                None => match Self::next_free_device_id_locked(&disk_runtimes) {
                    Some(device_id) => device_id,
                    None => {
                        drop(disk_runtimes);
                        if let Some(out_error_text) = out_error_text {
                            *out_error_text = String::from("no-free-devid");
                        }
                        return Err(media);
                    }
                },
            };

            if disk_runtimes.contains_key(&device_id) {
                drop(disk_runtimes);
                if let Some(out_error_text) = out_error_text {
                    *out_error_text = String::from("devid-already-exists");
                }
                return Err(media);
            }

            disk_config.device_id = Some(device_id);
            let runtime = Arc::new(RwLock::new(DiskRuntime::new(
                Arc::clone(&self.inner),
                &disk_config,
                device_id,
            )));
            {
                let mut runtime_guard = runtime.write().expect("disk runtime poisoned");
                runtime_guard.direct_write_capable = direct_write_capable;
                runtime_guard.media.instance = Some(Arc::from(media));
                runtime_guard.lifecycle.creating = true;
            }
            disk_runtimes.insert(device_id, Arc::clone(&runtime));
            (device_id, runtime)
        };

        let params = config::build_ak_disk_params(&disk_config, device_id, media_section);
        let mut handle: appkernel::AkDiskHandle = 0;
        // SAFETY: valid session, media ops and runtime context.
        let status = unsafe {
            appkernel::AkCreateDisk(
                session as appkernel::AkSessionHandle,
                &params,
                &AK_DISK_OPS,
                Arc::as_ptr(&runtime) as *mut c_void,
                &mut handle,
            )
        };
        if status != appkernel::AK_STATUS_SUCCESS {
            /* 只摘自己插入的那个 Arc；同一 devid 在这期间可能已被新的建盘
               复用，按 device_id 或 key 盲删会误伤。 */
            self.erase_disk_runtime_if_same(device_id, &runtime);
            let media = Self::take_runtime_media(runtime);
            /* SCSI 子驱动版本只在它启动时才知道；KMDF 用它上报的版本对比，
               不匹配就以 REVISION_MISMATCH 结束这次建盘。 */
            let error_text = if status == appkernel::STATUS_REVISION_MISMATCH {
                String::from("scsi-version-mismatch")
            } else {
                format_status_hex(status)
            };
            if let Some(out_error_text) = out_error_text {
                *out_error_text = error_text.clone();
            }
            self.append_log(format!(
                "[backend] create failed, devid={}, status={}",
                device_id,
                error_text
            ));
            return Err(media);
        }

        {
            let mut runtime_guard = runtime.write().expect("disk runtime poisoned");
            runtime_guard.lifecycle.handle = handle as usize;
            runtime_guard.lifecycle.creating = false;
        }

        let runtime_guard = runtime.read().expect("disk runtime poisoned");
        self.append_log(format!(
            "[backend] created devid={}, diskBytes={}, readOnly={}, queueDepth={}, writeSlotBytes={}, readWorkerCount={}, writeWorkerCount={}, ackBatchMaxRanges={}",
            device_id,
            runtime_guard.metadata.disk_size_bytes,
            read_only_to_text(runtime_guard.metadata.read_only),
            runtime_guard.queue_config.queue_depth,
            runtime_guard.queue_config.write_slot_bytes,
            runtime_guard.queue_config.read_worker_count,
            runtime_guard.queue_config.write_worker_count,
            runtime_guard.queue_config.ack_batch_max_ranges
        ));
        drop(runtime_guard);

        Ok(device_id)
    }

    /// 建盘失败：把还没有交给 AppKernel 的运行时拆开，取回介质实例并清掉
    /// 未提交记录。只在 runtime 从未注册进 map（或已经按 Arc 身份摘除）时
    /// 调用。
    fn take_runtime_media(runtime: Arc<RwLock<DiskRuntime>>) -> Box<dyn Media> {
        let mut runtime_guard = runtime.write().expect("disk runtime poisoned");
        runtime_guard.staging.clear_locked();
        runtime_guard
            .media
            .instance
            .take()
            .map(|media| Box::new(SharedMedia(media)) as Box<dyn Media>)
            .expect("runtime media should exist on create failure")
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
        device_id: u32,
        out_error_text: Option<&mut String>,
    ) -> bool {
        self.notify_managed_disk_data_changed_with(
            device_id,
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

    /// 应用侧拔出 / 删除盘的唯一入口。拆除前把 staging 里“已 ack、未提交”
    /// 的记录交给介质接管，和 `close()` 走同一实现；返回的介质由调用方在
    /// 盘锁外析构。要显式丢弃数据只能用
    /// [`Self::cold_eject_managed_disk_with_media`]。
    ///
    /// 返回 `Ok(Some(media))` 表示本次调用完成了拆除；`Ok(None)` 表示目标
    /// 已经不存在、已被别的调用者拆掉，或介质已经被接管走，调用方按成功
    /// no-op 处理；`Err` 才是真实失败。拆除会无限等待在途媒体拷贝和直写
    /// 目标归还，没有等待超时。
    pub fn remove_managed_disk_with_media(
        &self,
        device_id: u32,
        out_error_text: Option<&mut String>,
    ) -> Result<Option<Box<dyn Media>>, RemoveError> {
        let result = self.remove_managed_disk_with(device_id, StagingDisposition::Adopt);
        Self::fill_remove_error_text(&result, out_error_text);
        result
    }

    /// 网络盘冷拔：用户已在数据损坏确认框里同意丢弃未同步数据后调用。
    /// staging 里“已 ack、未提交”的记录和介质自己的 pending cache 一起
    /// 丢弃，不再尝试写回远端。这是唯一允许不接管 staging 的拆除入口。
    /// 三态结果与 [`Self::remove_managed_disk_with_media`] 相同。
    pub fn cold_eject_managed_disk_with_media(
        &self,
        device_id: u32,
        out_error_text: Option<&mut String>,
    ) -> Result<Option<Box<dyn Media>>, RemoveError> {
        let result = self.remove_managed_disk_with(device_id, StagingDisposition::Discard);
        Self::fill_remove_error_text(&result, out_error_text);
        result
    }

    fn fill_remove_error_text(
        result: &Result<Option<Box<dyn Media>>, RemoveError>,
        out_error_text: Option<&mut String>,
    ) {
        if let Err(error) = result {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = error.as_code();
            }
        }
    }

    fn remove_managed_disk_with(
        &self,
        device_id: u32,
        disposition: StagingDisposition,
    ) -> Result<Option<Box<dyn Media>>, RemoveError> {
        let session = *self.inner.session.lock().expect("session poisoned");
        if session == 0 {
            return Err(RemoveError::SessionNotOpen);
        }

        if self.inner.closing.load(std::sync::atomic::Ordering::Acquire) {
            return Err(RemoveError::SessionClosing);
        }

        /* 目标已经不在表里：拆除是幂等的，按“已经不存在”成功返回。 */
        let Some(runtime) = self.find_disk_runtime(device_id) else {
            return Ok(None);
        };

        self.remove_disk_runtime(&runtime, device_id, session, disposition)
    }

    /// `Ok(Some)` 和 `Ok(None)` 都算成功；只有 `Err` 返回 `false`。
    pub fn remove_managed_disk(&self, device_id: u32, out_error_text: Option<&mut String>) -> bool {
        self.remove_managed_disk_with_media(device_id, out_error_text)
            .is_ok()
    }

    /// 单盘拆除的唯一实现。`Removing` 标记在 runtime 锁内原子置位，只有置位
    /// 成功的调用者取走 handle 并推进拆除；第二个调用者等到标记复位后再按
    /// `removed` / 当前 handle 判断：前者已经拆掉就返回 `Ok(None)`，不会重复
    /// 调用 `AkRemoveDisk` 或提前释放 media。
    ///
    /// `AkRemoveDisk` 的新契约是“成功返回即句柄已 retire”，所以成功返回后这里
    /// 无条件清 handle、释放 media、按 Arc 身份摘除 runtime，不再按返回码保留
    /// 对象；`NOT_FOUND` 表示句柄已被并发 sweep/close retire，同样必须走本地
    /// 收口，不能当失败重试。介质已经被接管走（实例为空）也属于成功拆除，
    /// 返回 `Ok(None)`。
    fn remove_disk_runtime(
        &self,
        runtime: &Arc<RwLock<DiskRuntime>>,
        device_id: u32,
        session: usize,
        disposition: StagingDisposition,
    ) -> Result<Option<Box<dyn Media>>, RemoveError> {
        let handle = loop {
            let mut guard = runtime.write().expect("disk runtime poisoned");
            if guard.lifecycle.removing {
                /* 另一个调用者正在拆这块盘。等它收尾：成功会清 handle、置
                   `removed`，并在 release 完成后复位 removing；失败也会复位。
                   控制面才走这里，短睡足够。 */
                drop(guard);
                std::thread::sleep(std::time::Duration::from_millis(1));
                continue;
            }
            if guard.lifecycle.removed {
                /* 另一个调用者已经完成了 `AkRemoveDisk`，正在锁外接管 staging
                   或析构 media；这块盘对本次调用而言已经不存在。 */
                return Ok(None);
            }
            if guard.lifecycle.creating {
                return Err(RemoveError::DiskCreating);
            }
            if guard.lifecycle.handle == 0 {
                /* 生产路径：handle 还没建好，拆盘会和建盘抢同一个 runtime。
                   建盘窗口由 `creating` 覆盖；这里只剩真正的未就绪状态。 */
                #[cfg(not(test))]
                {
                    return Err(RemoveError::DiskHandleNotReady);
                }
            }
            if session == 0 {
                return Err(RemoveError::SessionNotOpen);
            }
            guard.lifecycle.removing = true;
            break guard.lifecycle.handle;
        };

        // SAFETY: valid disk handle taken from the runtime under its lock.
        // 单元测试用假 runtime（没有 AppKernel），不调用 FFI。
        #[cfg(not(test))]
        let status = unsafe { appkernel::AkRemoveDisk(handle as appkernel::AkDiskHandle) };
        #[cfg(test)]
        let status = {
            let _ = handle;
            appkernel::AK_STATUS_SUCCESS
        };
        if status != appkernel::AK_STATUS_SUCCESS
            && status != appkernel::AK_STATUS_NOT_FOUND
        {
            /* DEVICE_BUSY 表示拆除权在另一个调用者手里；INVALID_PARAMETER 等
               是宿主错误。两类都保留 handle，让上层按真实原因处理。 */
            {
                let mut guard = runtime.write().expect("disk runtime poisoned");
                guard.lifecycle.removing = false;
            }
            self.append_log(format!(
                "[backend] remove failed, devid={}, status={}",
                device_id,
                format_status_hex(status)
            ));
            return Err(RemoveError::RemoveFailed(status));
        }

        if status == appkernel::AK_STATUS_NOT_FOUND {
            /* AppKernel 已经 retire 了这个盘句柄（例如并发的 sweep/close 先
               完成）。本地仍然必须走完 media/staging 收口，按“已移除”处理，
               不能把已失效的 handle 当失败重试。 */
            self.append_log(format!(
                "[backend] remove found retired handle, devid={}",
                device_id
            ));
        }

        {
            let mut guard = runtime.write().expect("disk runtime poisoned");
            guard.lifecycle.handle = 0;
            /* 拆除闸门保持到 release 结束：`removing` 一开，新的
               `stage_write` / `write_target` 就会重新被接受，而这些记录/直写
               会撞上正在取走 media、接管 staging 的拆除方。 */
            guard.lifecycle.removed = true;
        }
        let media = self.release_disk_media(runtime, disposition);
        self.erase_disk_runtime_if_same(device_id, runtime);
        runtime
            .write()
            .expect("disk runtime poisoned")
            .lifecycle
            .removing = false;

        match media {
            Some(media) => {
                self.append_log(format!("[backend] removed devid={}", device_id));
                Ok(Some(media))
            }
            /* 介质已经被接管走（例如另一个路径先取走了实例）：拆除本身已经
               完成，按“已经不存在”成功收口。 */
            None => {
                self.append_log(format!(
                    "[backend] removed devid={}, media=already-gone",
                    device_id
                ));
                Ok(None)
            }
        }
    }

    /// 拆除会话下的全部盘。逐盘走同一个 `remove_disk_runtime`，不再维护
    /// “哪些盘被保留、哪些已删”的第二套分支；每块盘都按 Discard 收口，
    /// media 在锁外析构。
    ///
    /// `Ok(None)` 按已经拆除处理；`Err` 记日志并把 handle 清零，关闭结束后
    /// 表里不能留下一个非零句柄。
    pub(super) fn remove_all_managed_disks_internal(&self) {
        let runtime_list = self.snapshot_disk_runtimes();
        let session = *self.inner.session.lock().expect("session poisoned");

        for runtime in runtime_list {
            let device_id = runtime
                .read()
                .expect("disk runtime poisoned")
                .metadata
                .device_id;
            match self.remove_disk_runtime(
                &runtime,
                device_id,
                session,
                StagingDisposition::Discard,
            ) {
                Ok(Some(media)) => drop(media),
                Ok(None) => {}
                Err(error) => {
                    self.append_log(format!(
                        "[backend] removeAll failed, devid={}, reason={}",
                        device_id,
                        error.as_code()
                    ));
                    runtime
                        .write()
                        .expect("disk runtime poisoned")
                        .lifecycle
                        .handle = 0;
                }
            }
        }

        self.append_log("[backend] removedAll=true".to_string());
    }

    /// 拆一块盘的唯一实现：锁内只 `take()` 出 `Arc`、staging 记录和
    /// backlog 计数，接管与析构都在锁外。`close()`、应用侧拔出/删除、
    /// 系统弹出删盘都走这里，差别只在 [`StagingDisposition`]。
    ///
    /// `Adopt` 把“已 ack、未拿到提交回执”的写交给 media 的接管路径（与系统
    /// 弹出同一入口），不能静默丢弃；`Discard` 只给用户确认过数据损坏的
    /// 网络盘冷拔用。返回的介质不在这里析构，调用方必须在盘锁外 drop。
    ///
    /// 两个等待都没有超时：提交线程必须归还介质实例，微端口必须归还直写
    /// 目标，否则接管写或析构会撞上仍在进行的裸指针拷贝。介质实例在等待
    /// 之后仍为空，说明它已经被别的路径接管走，按“已经不存在”返回 `None`。
    fn release_disk_media(
        &self,
        runtime: &Arc<RwLock<DiskRuntime>>,
        disposition: StagingDisposition,
    ) -> Option<Box<dyn Media>> {
        let device_id = runtime
            .read()
            .expect("disk runtime poisoned")
            .metadata
            .device_id;
        /* 提交线程会把介质实例借出（`media_copy_active`）；无限等它归还，
           否则下面会把“正在拷贝”误判成介质已经不存在。 */
        wait_for_media_instance(runtime);
        /* 关闸之后不会再有新的直写目标；等已经在微端口手里的目标回来，接管
           写和析构才不会撞上还在进行的裸指针拷贝。 */
        if runtime
            .read()
            .expect("disk runtime poisoned")
            .direct_writes
            .load(std::sync::atomic::Ordering::SeqCst)
            != 0
        {
            self.append_log(format!(
                "[backend] waiting for direct writes, devid={}",
                device_id
            ));
            wait_for_direct_write_targets(runtime);
        }

        let (media, records, moved_fragments) = {
            let mut runtime_guard = runtime.write().expect("disk runtime poisoned");
            let records = runtime_guard.staging.take_all_locked();
            let moved_fragments: usize = records
                .iter()
                .map(|(_, record)| record.fragments.len())
                .sum();
            release_backlog_locked(&mut runtime_guard, moved_fragments);
            (
                runtime_guard.media.instance.take(),
                records,
                moved_fragments,
            )
        };
        let media = media.map(|media| Box::new(SharedMedia(media)) as Box<dyn Media>);

        match disposition {
            StagingDisposition::Adopt => {
                self.adopt_staged_records(device_id, media.as_deref(), records);
            }
            StagingDisposition::Discard => {
                if moved_fragments != 0 {
                    self.append_log(format!(
                        "[backend] cold eject discarded staged writes, devid={}, fragments={}",
                        device_id, moved_fragments
                    ));
                }
                if let Some(media) = media.as_ref() {
                    media.discard_pending();
                }
            }
        }

        /* 锁已释放：调用方 drop 时 NetworkMedia 在这里排空/丢弃 cache 和
           adopted 队列。 */
        media
    }

    fn adopt_staged_records(
        &self,
        device_id: u32,
        media: Option<&dyn Media>,
        records: Vec<(u64, StagedWriteRecord)>,
    ) {
        if records.is_empty() {
            return;
        }

        let fragment_count: usize = records
            .iter()
            .map(|(_, record)| record.fragments.len())
            .sum();
        let writes: Vec<(u64, Vec<u8>)> = records
            .iter()
            .flat_map(|(_, record)| record.fragments.values())
            .map(|fragment| (fragment.disk_offset_bytes, fragment.payload().to_vec()))
            .collect();

        let Some(media) = media else {
            self.append_log(format!(
                "[backend] dropped staged writes, devid={}, fragments={}, reason=media-not-available",
                device_id, fragment_count
            ));
            return;
        };

        match media.adopt_pending(writes) {
            Ok(accepted) => self.append_log(format!(
                "[backend] handed off staged writes, devid={}, fragments={}, accepted={}",
                device_id, fragment_count, accepted
            )),
            Err(error) => self.append_log(format!(
                "[backend] failed to hand off staged writes, devid={}, fragments={}, reason={}",
                device_id,
                fragment_count,
                error.as_code()
            )),
        }
    }

    pub(super) fn notify_managed_disk_data_changed_with<QueryDiskStateFn, NotifyDiskDataChangedFn>(
        &self,
        device_id: u32,
        out_error_text: Option<&mut String>,
        mut query_disk_state_fn: QueryDiskStateFn,
        mut notify_disk_data_changed_fn: NotifyDiskDataChangedFn,
    ) -> bool
    where
        QueryDiskStateFn:
            FnMut(appkernel::AkDiskHandle, &mut appkernel::AkDiskState) -> appkernel::AkStatus,
        NotifyDiskDataChangedFn:
            FnMut(appkernel::AkDiskHandle) -> appkernel::AkStatus,
    {
        let session = *self.inner.session.lock().expect("session poisoned");
        if session == 0 {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = String::from("session-not-open");
            }
            return false;
        }

        let Some(runtime) = self.find_disk_runtime(device_id) else {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = String::from("devid-not-found");
            }
            return false;
        };

        let runtime_guard = runtime.read().expect("disk runtime poisoned");
        if runtime_guard.lifecycle.handle == 0 || runtime_guard.lifecycle.removing {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = String::from("disk-handle-not-ready");
            }
            return false;
        }
        let disk = runtime_guard.lifecycle.handle as appkernel::AkDiskHandle;

        let mut disk_state = make_empty_disk_state();
        let query_status = query_disk_state_fn(disk, &mut disk_state);
        if query_status == appkernel::AK_STATUS_NOT_FOUND {
            /* 句柄已被并发 remove/sweep retire：这块盘对通知而言已经不存在，
               按成功 no-op 收口，避免宿主每轮轮询都报同一个失效错误。 */
            self.append_log(format!(
                "[backend] notify skipped, devid={}, disk already retired",
                device_id
            ));
            return true;
        }
        if query_status != appkernel::AK_STATUS_SUCCESS {
            if let Some(out_error_text) = out_error_text {
                *out_error_text = format!(
                    "query-disk-state-failed({})",
                    format_status_hex(query_status)
                );
            }
            self.append_log(format!(
                "[backend] query disk state before notify failed, devid={}, status={}",
                device_id,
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
                "[backend] notify data changed rejected, devid={}, lifecycle={}",
                device_id,
                lifecycle_to_text(disk_state.lifecycle)
            ));
            return false;
        }

        let status = notify_disk_data_changed_fn(disk);
        if status == appkernel::AK_STATUS_NOT_FOUND {
            self.append_log(format!(
                "[backend] notify skipped, devid={}, disk retired during call",
                device_id
            ));
            return true;
        }
        if status != appkernel::AK_STATUS_SUCCESS {
            if let Some(out_error_text) = out_error_text {
                *out_error_text =
                    format!("notify-data-changed-failed({})", format_status_hex(status));
            }
            self.append_log(format!(
                "[backend] notify data changed failed, devid={}, status={}",
                device_id,
                format_status_hex(status)
            ));
            return false;
        }

        self.append_log(format!(
            "[backend] notify data changed, devid={}",
            device_id
        ));
        true
    }
}

/// 弹出接管结果。`accepted` 是已经交给 media 的片段数，`remaining` 是 media
/// 独立缓冲里还没写完的条数。系统弹出路径先回 ack 再刷盘，所以 ack 里的
/// `remaining` 是接管时刻的采样，不代表 ack 之后才开始的写回结果。
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct AdoptOutcome {
    pub accepted: u32,
    pub remaining: u32,
}

/// 驱动从交付 `StopRequest` 起等 `StopResponse` 的总预算，对应驱动侧
/// `YUME_STOP_ACK_TIMEOUT_MS`（`stop.c` 的 3000）。宿主不拿它当自己的
/// 等待上限，只用它约束下面 adopt 预算的取值。
pub const STOP_ACK_TIMEOUT: std::time::Duration = std::time::Duration::from_secs(3);

/// 宿主侧接管 staging 的预算。它只覆盖“把 staging 记录和介质取到调用方
/// 手里”这一步所有权转移；阻塞的 `adopt_pending` 刷盘在回 ack 之后才做。
/// 取 2 秒：比驱动的 3 秒少 1 秒，留给 100 ms 的事件轮询和 ack 传输，
/// 与 `docs/protocols/driver-app/io-lifecycle.md` 的“应用侧接管等待上限
/// 2 秒”是同一个数。所有宿主共用这一个常量。
pub const STOP_ADOPT_TIMEOUT: std::time::Duration = std::time::Duration::from_millis(2_000);

/* adopt 预算必须严格小于 ack 传输预算，否则宿主可能在驱动超时之后才回 ack。 */
const _: () = assert!(STOP_ADOPT_TIMEOUT.as_millis() < STOP_ACK_TIMEOUT.as_millis());

/// `settle_stop_pending` 的三种结果。`Adopted` 携带 media 已接受的片段数和
/// 独立缓冲里仍未写完的条数，宿主据此决定是直接释放还是停泊继续同步。
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum StopSettleOutcome {
    Adopted { accepted: u32, remaining: u32 },
    Rejected,
    AckLost,
}

/// adopt + ack 的唯一实现。宿主调用 `BackendContext::settle_stop_pending`；
/// 这里把外部动作做成闭包，测试可以直接注入成功、失败和老 attempt 的驱动
/// 行为，而不需要打开 AppKernel 会话。
///
/// `adopt` 只做所有权转移并返回要回给驱动的结果，连同刷盘动作一起返回；
/// 这里保证先 `report` 再执行刷盘。`adopt_pending` 一旦进入不可取消，
/// 放在 ack 之前会把 ack 顶出驱动的 3 秒预算。
pub fn settle_stop_pending_with<A, F, R>(
    device_id: u32,
    attempt: u32,
    timeout: std::time::Duration,
    adopt: A,
    report: R,
) -> StopSettleOutcome
where
    A: FnOnce(u32, std::time::Duration) -> Option<(AdoptOutcome, F)>,
    F: FnOnce(),
    R: FnOnce(u32, u32, u32, u32, u32) -> bool,
{
    let Some((outcome, writeback)) = adopt(device_id, timeout) else {
        /* 接管失败也必须回 ack，驱动才能结束等待并保留 devid。 */
        let _ = report(device_id, 1, 0, 0, attempt);
        return StopSettleOutcome::Rejected;
    };

    let acked = report(
        device_id,
        0,
        outcome.accepted,
        outcome.remaining,
        attempt,
    );
    /* 记录的所有权已经转移，ack 也已经发出；刷盘失败不能再回退成失败 ack，
       只能记日志。 */
    writeback();

    if acked {
        StopSettleOutcome::Adopted {
            accepted: outcome.accepted,
            remaining: outcome.remaining,
        }
    } else {
        StopSettleOutcome::AckLost
    }
}

impl BackendContext {
    /// 系统弹出路径的收尾入口：在预算内把 staging 的所有权转移出来，执行
    /// 可能阻塞的刷盘。成功/失败 ack 由 AppKernel 在 on_event 返回后统一发给
    /// 驱动，宿主不再单独发 ack。
    pub fn settle_stop_pending(
        &self,
        device_id: u32,
        attempt: u32,
        timeout: std::time::Duration,
    ) -> StopSettleOutcome {
        settle_stop_pending_with(
            device_id,
            attempt,
            timeout,
            |device_id, timeout| {
                let pending = self.take_managed_disk_staging(device_id, timeout)?;
                let outcome = pending.outcome_before_writeback();
                Some((
                    outcome,
                    move || {
                        let _ = pending.finish(self, true);
                    },
                ))
            },
            |_, _, _, _, _| true,
        )
    }

    /// 系统弹出（START STOP UNIT, LoEj=1）的非 ack 路径：把 staging 里
    /// “已 ack、未提交”的记录整体移交给 media。同步完成刷盘，失败时记录
    /// 原样放回 staging 并返回 `None`。需要回驱动 ack 的路径用
    /// `settle_stop_pending`，那里 ack 先于刷盘。
    pub fn adopt_managed_disk_staging(
        &self,
        device_id: u32,
        timeout: std::time::Duration,
    ) -> Option<AdoptOutcome> {
        let pending = self.take_managed_disk_staging(device_id, timeout)?;
        pending.finish(self, false)
    }

    /// 接管第一阶段：只在锁内做所有权转移（取走媒体实例、置
    /// `media_copy_active`、把 staging 记录整体取出），必须在 ack 预算内完成。
    /// 阻塞的写回不在这里做，见 `PendingAdoption::finish`。
    pub(super) fn take_managed_disk_staging(
        &self,
        device_id: u32,
        timeout: std::time::Duration,
    ) -> Option<PendingAdoption> {
        let runtime = self.find_disk_runtime(device_id)?;
        let deadline = std::time::Instant::now() + timeout;
        /* 事件取走时就已过预算的路径不再开始接管：驱动已经按超时判定了，
           这时转移所有权只会制造一个过期的 ack。 */
        if std::time::Instant::now() >= deadline {
            return None;
        }

        loop {
            match runtime.try_write() {
                Ok(mut guard) => {
                    if guard.media_readers.load(std::sync::atomic::Ordering::Acquire) == 0 {
                        /* 提交线程写媒体时会把实例暂时取走（media_copy_active）。
                           这时不能假装“接管成功”：等它回来再接管，等不到就按
                           失败处理（驱动会让弹出失败、设备保留）。 */
                        let Some(media) = guard.media.instance.take() else {
                            drop(guard);
                            if std::time::Instant::now() >= deadline {
                                return None;
                            }
                            std::thread::sleep(std::time::Duration::from_micros(50));
                            continue;
                        };
                        guard
                            .media_copy_active
                            .store(true, std::sync::atomic::Ordering::Release);

                        let records = guard.staging.take_all_locked();
                        let moved_fragments: usize =
                            records.iter().map(|(_, record)| record.fragments.len()).sum();
                        return Some(PendingAdoption {
                            device_id,
                            runtime: Arc::clone(&runtime),
                            media,
                            records,
                            moved_fragments,
                        });
                    }
                }
                Err(std::sync::TryLockError::WouldBlock) => {}
                Err(std::sync::TryLockError::Poisoned(_)) => panic!("disk runtime poisoned"),
            }

            if std::time::Instant::now() >= deadline {
                return None;
            }
            std::thread::sleep(std::time::Duration::from_micros(50));
        }
    }
}

/// 接管第二阶段所需的全部状态：记录已经离开 staging，介质实例也已经被
/// 取到调用方手里，刷盘还没开始。
pub(super) struct PendingAdoption {
    device_id: u32,
    runtime: Arc<RwLock<DiskRuntime>>,
    media: Arc<dyn Media>,
    records: Vec<(u64, StagedWriteRecord)>,
    moved_fragments: usize,
}

/// 已收到 StopRequest、完成可逆准备并等待 StopResult 的盘状态。
pub(super) struct PendingStop {
    pub(super) attempt: u32,
    pub(super) pending: PendingAdoption,
}

impl PendingAdoption {
    /// 回 ack 时能给出的结果：所有片段的所有权都已转移，但写回还没开始，
    /// 所以都算“尚未写完”。
    pub(super) fn outcome_before_writeback(&self) -> AdoptOutcome {
        AdoptOutcome {
            accepted: self.moved_fragments as u32,
            remaining: self.moved_fragments as u32,
        }
    }

    /// 执行 `adopt_pending` 写回/刷盘并归还介质实例。`handoff_reported`
    /// 表示调用方已经把“接管成功”的 ack 发给了驱动：此时失败不能再把记录
    /// 放回 staging（devid 马上会被删除），只记日志；否则按失败回滚。
    pub(super) fn finish(self, context: &BackendContext, handoff_reported: bool) -> Option<AdoptOutcome> {
        let writes: Vec<(u64, Vec<u8>)> = self
            .records
            .iter()
            .flat_map(|(_, record)| record.fragments.values())
            .map(|fragment| (fragment.disk_offset_bytes, fragment.payload().to_vec()))
            .collect();
        let adopt_result = self.media.adopt_pending(writes);
        let remaining = self.media.adopted_count();

        /* 第二次取锁：接管期间 devid 可能已被删除、session 可能已关闭，这些
           路径会把 runtime 从 `disk_runtimes` 摘掉。只有当它仍挂在同一个
           devid 上时才允许把媒体放回去，否则等于复活一个已经被摘除的对象。 */
        let mut guard = self.runtime.write().expect("disk runtime poisoned");
        guard
            .media_copy_active
            .store(false, std::sync::atomic::Ordering::Release);

        if context.runtime_is_registered(self.device_id, &self.runtime) {
            guard.media.instance = Some(self.media);
            match adopt_result {
                Ok(accepted) => {
                    /* 记录已经离开 staging，计数必须同步扣减，
                    slot 缓冲随记录一起交给 media，不再回池。 */
                    release_backlog_locked(&mut guard, self.moved_fragments);
                    Some(AdoptOutcome {
                        accepted: accepted as u32,
                        remaining: remaining as u32,
                    })
                }
                Err(error) => {
                    if handoff_reported {
                        context.append_log(format!(
                            "[backend] adopt writeback failed after ack, devid={}, fragments={}, reason={}",
                            self.device_id,
                            self.moved_fragments,
                            error.as_code()
                        ));
                    } else {
                        guard.staging.restore_all_locked(self.records);
                    }
                    None
                }
            }
        } else {
            drop(guard);
            /* runtime 已失效：媒体不能放回去，它随局部变量一起析构，`Drop`
               仍做最后一次写回尝试。接管成功时如实返回接管数（records 已经
               离开 staging，报失败会让它们不可恢复）；ack 会由调用方按已摘除
               的 devid 失败，宿主走 `AckLost` 释放路径。 */
            match adopt_result {
                Ok(accepted) => Some(AdoptOutcome {
                    accepted: accepted as u32,
                    remaining: remaining as u32,
                }),
                Err(error) => {
                    if handoff_reported {
                        context.append_log(format!(
                            "[backend] adopt writeback failed after ack, devid={}, fragments={}, reason={}",
                            self.device_id,
                            self.moved_fragments,
                            error.as_code()
                        ));
                    }
                    None
                }
            }
        }
    }

    /// StopResult 失败：把本次取走的记录按介质正常写路径写回（网络盘有 cache
    /// 时进入 cache，无 cache 时直接写远端；文件和内存盘写回自身），然后归还
    /// 介质实例、清 `media_copy_active`；写失败时把记录放回 staging，数据不丢。
    pub(super) fn rollback(self, context: &BackendContext) {
        let mut write_result = Ok(());
        for (_, record) in &self.records {
            for fragment in record.fragments.values() {
                if let Err(error) = self
                    .media
                    .write_locked(fragment.disk_offset_bytes, fragment.payload())
                {
                    write_result = Err(error);
                    break;
                }
            }
            if write_result.is_err() {
                break;
            }
        }

        let mut guard = self.runtime.write().expect("disk runtime poisoned");
        guard
            .media_copy_active
            .store(false, std::sync::atomic::Ordering::Release);

        if context.runtime_is_registered(self.device_id, &self.runtime) {
            guard.media.instance = Some(self.media);
            match write_result {
                Ok(()) => {
                    release_backlog_locked(&mut guard, self.moved_fragments);
                    context.append_log(format!(
                        "[backend] stop rollback wrote staging, devid={}, fragments={}",
                        self.device_id, self.moved_fragments
                    ));
                }
                Err(error) => {
                    context.append_log(format!(
                        "[backend] stop rollback write failed, devid={}, fragments={}, reason={}",
                        self.device_id,
                        self.moved_fragments,
                        error.as_code()
                    ));
                    guard.staging.restore_all_locked(self.records);
                }
            }
        } else {
            drop(guard);
            context.append_log(format!(
                "[backend] stop rollback runtime gone, devid={}",
                self.device_id
            ));
        }
    }

    /// 关闭时尚未收到 StopResult 的准备：归还介质并把记录放回 staging，
    /// 让随后的 Discard 拆除统一清理。
    pub(super) fn restore_for_discard(self, context: &BackendContext) {
        let mut guard = self.runtime.write().expect("disk runtime poisoned");
        guard
            .media_copy_active
            .store(false, std::sync::atomic::Ordering::Release);
        if context.runtime_is_registered(self.device_id, &self.runtime) {
            guard.media.instance = Some(self.media);
            guard.staging.restore_all_locked(self.records);
        }
    }
}

impl BackendContext {
    /// 重新取锁后确认 runtime 仍然挂在同一 devid 上。devid 删除和 session
    /// 清空都会把它从 `disk_runtimes` 摘掉；`device_id` 还可能被新盘复用，
    /// 所以比较 Arc 身份而不是只看 key 存在。
    fn runtime_is_registered(
        &self,
        device_id: u32,
        runtime: &Arc<RwLock<DiskRuntime>>,
    ) -> bool {
        self.inner
            .disk_runtimes
            .lock()
            .expect("disk map poisoned")
            .get(&device_id)
            .is_some_and(|registered| Arc::ptr_eq(registered, runtime))
    }
}
