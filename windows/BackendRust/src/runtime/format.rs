use std::sync::OnceLock;

use crate::appkernel;
use crate::types;
use crate::win32;

use super::model::Inner;

pub(super) fn format_status_hex(status: appkernel::AkStatus) -> String {
    format!("0x{:08X}", status as u32)
}

pub(super) fn format_version_be(version_be: u32) -> String {
    format!(
        "{}.{}.{}.{}",
        (version_be >> 24) & 0xff,
        (version_be >> 16) & 0xff,
        (version_be >> 8) & 0xff,
        version_be & 0xff
    )
}

pub(super) fn format_version_be_if_known(version_be: u32) -> String {
    if version_be == 0 {
        return String::new();
    }

    format_version_be(version_be)
}

pub(super) fn make_component_version_snapshot(
    appkernel_version_be: u32,
    kmdf_version_be: u32,
    scsi_version_be: u32,
) -> types::ComponentVersionSnapshot {
    types::ComponentVersionSnapshot {
        appkernel_version_text: format_version_be_if_known(appkernel_version_be),
        kmdf_version_text: format_version_be_if_known(kmdf_version_be),
        scsi_version_text: format_version_be_if_known(scsi_version_be),
    }
}

pub(super) fn lifecycle_to_text(lifecycle: appkernel::AkLifecycleState) -> &'static str {
    match lifecycle {
        appkernel::AkLifecycleState::Init => "init",
        appkernel::AkLifecycleState::Starting => "starting",
        appkernel::AkLifecycleState::Running => "running",
        appkernel::AkLifecycleState::Removing => "removing",
        appkernel::AkLifecycleState::Closing => "closing",
        appkernel::AkLifecycleState::Closed => "closed",
        appkernel::AkLifecycleState::Broken => "broken",
    }
}

pub(super) fn map_disk_response_type(
    response_type: appkernel::AkResponseType,
) -> types::ManagedDiskResponseType {
    match response_type {
        appkernel::AkResponseType::DiskOnline => types::ManagedDiskResponseType::DiskOnline,
        appkernel::AkResponseType::DiskRemoved => types::ManagedDiskResponseType::DiskRemoved,
        appkernel::AkResponseType::WriteFinalCommitted => {
            types::ManagedDiskResponseType::WriteFinalCommitted
        }
        appkernel::AkResponseType::WriteFinalRejected => {
            types::ManagedDiskResponseType::WriteFinalRejected
        }
    }
}

pub(super) fn map_session_notice_type(
    notice_type: appkernel::AkSessionNoticeType,
) -> types::ManagedSessionNoticeType {
    match notice_type {
        appkernel::AkSessionNoticeType::Broken => types::ManagedSessionNoticeType::Broken,
    }
}

pub(super) fn map_disk_event_type(
    event_type: appkernel::AkDiskEventType,
) -> types::ManagedDiskEventType {
    match event_type {
        appkernel::AkDiskEventType::Reserved0 => types::ManagedDiskEventType::Reserved0,
        appkernel::AkDiskEventType::TargetRemoved => types::ManagedDiskEventType::TargetRemoved,
        appkernel::AkDiskEventType::StopPending => types::ManagedDiskEventType::StopPending,
    }
}

pub(super) fn disk_event_type_to_text(event_type: appkernel::AkDiskEventType) -> &'static str {
    match event_type {
        appkernel::AkDiskEventType::Reserved0 => "reserved0",
        appkernel::AkDiskEventType::TargetRemoved => "TargetRemoved",
        appkernel::AkDiskEventType::StopPending => "StopPending",
    }
}

pub(super) fn wide_from_multibyte(text: *const i8, code_page: u32) -> String {
    if text.is_null() {
        return String::new();
    }

    // SAFETY: Windows API length query.
    let length =
        unsafe { win32::MultiByteToWideChar(code_page, 0, text, -1, core::ptr::null_mut(), 0) };
    if length <= 1 {
        return String::new();
    }

    let mut buffer = vec![0u16; length as usize];
    // SAFETY: allocated target buffer.
    let written =
        unsafe { win32::MultiByteToWideChar(code_page, 0, text, -1, buffer.as_mut_ptr(), length) };
    if written <= 1 {
        return String::new();
    }

    if let Some(&0) = buffer.last() {
        buffer.pop();
    }
    String::from_utf16_lossy(&buffer)
}

pub(super) fn wide_from_text(text: *const i8) -> String {
    let result = wide_from_multibyte(text, win32::CP_UTF8);
    if !result.is_empty() {
        return result;
    }
    wide_from_multibyte(text, win32::CP_ACP)
}

pub(super) fn read_only_to_text(read_only: bool) -> &'static str {
    if read_only { "true" } else { "false" }
}

pub(super) fn make_empty_disk_state() -> appkernel::AkDiskState {
    appkernel::AkDiskState {
        lifecycle: appkernel::AkLifecycleState::Init,
        target_id: 0,
        disk_runtime_id: 0,
        read_workers_running: 0,
        write_workers_running: 0,
        ack_flusher_running: 0,
        last_error: 0,
    }
}

/// 调试器输出默认只在 debug 构建或显式设置 `YUMEDISK_DEBUG_LOG` 时开启。
/// 内存日志不受影响，`YUMEDISK_DUMP_LOG` 和诊断仍然能拿到完整内容。
fn debug_output_enabled() -> bool {
    static ENABLED: OnceLock<bool> = OnceLock::new();
    *ENABLED.get_or_init(|| {
        cfg!(debug_assertions) || std::env::var_os("YUMEDISK_DEBUG_LOG").is_some()
    })
}

pub(super) fn append_log_inner(inner: &Inner, text: String) {
    {
        let mut log_lines = inner.log_lines.lock().expect("log_lines poisoned");
        if log_lines.len() >= types::MAX_BUFFERED_LOG_LINES {
            log_lines.remove(0);
        }
        log_lines.push(text.clone());
    }

    if !debug_output_enabled() {
        return;
    }

    let mut wide_text: Vec<u16> = text.encode_utf16().collect();
    wide_text.push('\n' as u16);
    wide_text.push(0);
    // SAFETY: null-terminated UTF-16 buffer.
    unsafe { win32::OutputDebugStringW(wide_text.as_ptr()) };
}
