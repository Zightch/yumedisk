//! 系统弹出：按 INQUIRY 身份找到 YumeDisk 的物理盘，直接下发
//! `START STOP UNIT(LoEj=1)`。这条 CDB 和资源管理器“弹出”落到驱动里的是
//! 同一条两段弹出路径；打开 `\\.\PhysicalDriveN` 需要管理员权限。
//!
//! 只用于 `test system-eject-200`。查找按 Vendor/Product 匹配，不依赖盘符，
//! 也不要求盘已经格式化。

#![cfg(target_os = "windows")]

use std::ffi::OsStr;
use std::iter;
use std::os::windows::ffi::OsStrExt;
use std::ptr;
use std::thread;
use std::time::Duration;
use std::time::Instant;

use windows_sys::Win32::Foundation::{
    CloseHandle, ERROR_ACCESS_DENIED, HANDLE, INVALID_HANDLE_VALUE,
};
use windows_sys::Win32::Storage::FileSystem::{
    CreateFileW, FILE_ATTRIBUTE_NORMAL, FILE_GENERIC_READ, FILE_GENERIC_WRITE, FILE_SHARE_READ,
    FILE_SHARE_WRITE, OPEN_EXISTING,
};
use windows_sys::Win32::System::IO::DeviceIoControl;

const IOCTL_STORAGE_QUERY_PROPERTY: u32 = 0x002D_1400;
const IOCTL_SCSI_PASS_THROUGH_DIRECT: u32 = 0x0004_D014;
const STORAGE_DEVICE_PROPERTY: u32 = 0;
const PROPERTY_STANDARD_QUERY: u32 = 0;
const MAX_DRIVES: u32 = 32;
const QUERY_BUFFER_BYTES: usize = 1024;

#[repr(C)]
struct ScsiPassThroughDirect {
    length: u16,
    scsi_status: u8,
    path_id: u8,
    scsi_target: u8,
    lun: u8,
    cdb_length: u8,
    sense_info_length: u8,
    data_in: u8,
    data_transfer_length: u32,
    time_out_value: u32,
    data_buffer: *mut core::ffi::c_void,
    sense_info_offset: u32,
    cdb: [u8; 16],
}

fn open_drive(number: u32) -> Option<HANDLE> {
    let path = format!("\\\\.\\PhysicalDrive{number}");
    let wide: Vec<u16> = OsStr::new(&path)
        .encode_wide()
        .chain(iter::once(0))
        .collect();
    let handle = unsafe {
        CreateFileW(
            wide.as_ptr(),
            FILE_GENERIC_READ | FILE_GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            ptr::null(),
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            ptr::null_mut(),
        )
    };
    if handle == INVALID_HANDLE_VALUE {
        None
    } else {
        Some(handle)
    }
}

fn close_drive(handle: HANDLE) {
    unsafe {
        CloseHandle(handle);
    }
}

/// 读 `STORAGE_DEVICE_DESCRIPTOR` 的 vendor/product；偏移量从描述符头部取。
fn query_identity(handle: HANDLE) -> Option<(String, String)> {
    let mut query = [0u8; 12];
    query[0..4].copy_from_slice(&STORAGE_DEVICE_PROPERTY.to_ne_bytes());
    query[4..8].copy_from_slice(&PROPERTY_STANDARD_QUERY.to_ne_bytes());

    let mut buffer = [0u8; QUERY_BUFFER_BYTES];
    let mut returned = 0u32;
    let ok = unsafe {
        DeviceIoControl(
            handle,
            IOCTL_STORAGE_QUERY_PROPERTY,
            query.as_ptr().cast(),
            query.len() as u32,
            buffer.as_mut_ptr().cast(),
            buffer.len() as u32,
            &mut returned,
            ptr::null_mut(),
        )
    };
    if ok == 0 || returned < 36 {
        return None;
    }

    let vendor_offset = u32::from_ne_bytes(buffer[12..16].try_into().unwrap()) as usize;
    let product_offset = u32::from_ne_bytes(buffer[16..20].try_into().unwrap()) as usize;
    /* INQUIRY 的 vendor/product 是空格填充的定长字段，短于上限时才补 NUL；
    不能按 C 字符串读到 NUL，否则短 vendor 会把 product 一起读进来。 */
    Some((
        read_field(&buffer, vendor_offset, 8),
        read_field(&buffer, product_offset, 16),
    ))
}

fn read_field(buffer: &[u8], offset: usize, length: usize) -> String {
    if offset == 0 || offset >= buffer.len() {
        return String::new();
    }
    let end = (offset + length).min(buffer.len());
    String::from_utf8_lossy(&buffer[offset..end])
        .trim_matches(|character| character == '\0' || character == ' ')
        .to_string()
}

fn is_yume_identity(identity: &Option<(String, String)>) -> bool {
    identity.as_ref().is_some_and(|(vendor, product)| {
        vendor.eq_ignore_ascii_case("Zightch") && product.eq_ignore_ascii_case("YumeDisk")
    })
}

/// 是否还能看到一个 YumeDisk 物理盘。系统移除后 PnP 节点可能比应用侧收尾
/// 晚一步消失；下一轮建盘前要等它走完，否则会拿到正在拆除的旧 PDO。
pub(super) fn yume_drive_present() -> bool {
    for number in 0..MAX_DRIVES {
        let Some(handle) = open_drive(number) else {
            continue;
        };
        let identity = query_identity(handle);
        close_drive(handle);
        if is_yume_identity(&identity) {
            return true;
        }
    }
    false
}

/// 等所有 YumeDisk 物理盘消失。返回 false 表示超时仍有残留节点。
pub(super) fn wait_no_yume_drive(timeout: Duration) -> bool {
    let deadline = Instant::now() + timeout;
    while yume_drive_present() {
        if Instant::now() >= deadline {
            return false;
        }
        thread::sleep(Duration::from_millis(50));
    }
    true
}

/// 在超时内按 INQUIRY 身份找到唯一一块 YumeDisk 物理盘。
pub(super) fn find_yume_drive(timeout: Duration) -> Result<u32, String> {
    let deadline = Instant::now() + timeout;
    let mut saw_access_denied = false;
    let debug = std::env::var_os("YUMEDISK_EJECT_DEBUG").is_some();

    loop {
        for number in 0..MAX_DRIVES {
            let Some(handle) = open_drive(number) else {
                if std::io::Error::last_os_error().raw_os_error()
                    == Some(ERROR_ACCESS_DENIED as i32)
                {
                    saw_access_denied = true;
                }
                continue;
            };
            let identity = query_identity(handle);
            close_drive(handle);
            let is_yume = is_yume_identity(&identity);
            if debug {
                eprintln!("eject-debug drive={number} identity={identity:?} yume={is_yume}");
            }
            if is_yume {
                return Ok(number);
            }
        }

        if Instant::now() >= deadline {
            if saw_access_denied {
                return Err(
                    "cannot open physical drives; run rust-cli as administrator".to_string()
                );
            }
            return Err("no YumeDisk physical drive found".to_string());
        }
        thread::sleep(Duration::from_millis(50));
    }
}

/// 下发 `START STOP UNIT(LoEj=1)`，和系统安全弹出落到驱动的是同一条 CDB。
pub(super) fn eject_drive(number: u32) -> Result<(), String> {
    let handle = open_drive(number).ok_or_else(|| {
        format!(
            "cannot open PhysicalDrive{number}: {} (run rust-cli as administrator)",
            std::io::Error::last_os_error()
        )
    })?;

    let header_size = std::mem::size_of::<ScsiPassThroughDirect>();
    let sense_length = 32usize;
    let total = header_size + sense_length;
    /* u64 数组保证 8 字节对齐，再把头部当结构体用；sense 数据放在结构体之后。 */
    let mut raw = vec![0u64; total.div_ceil(8)];
    let base = raw.as_mut_ptr() as *mut u8;
    let request = base as *mut ScsiPassThroughDirect;

    unsafe {
        (*request).length = header_size as u16;
        (*request).scsi_status = 0;
        (*request).path_id = 0;
        (*request).scsi_target = 0;
        (*request).lun = 0;
        (*request).cdb_length = 6;
        (*request).sense_info_length = sense_length as u8;
        (*request).data_in = 0;
        (*request).data_transfer_length = 0;
        (*request).time_out_value = 20;
        (*request).data_buffer = ptr::null_mut();
        (*request).sense_info_offset = header_size as u32;
        (*request).cdb = [0u8; 16];
        // START STOP UNIT：LoEj=1、Start=0，不带 NO_FLUSH / IMMED。
        (*request).cdb[0] = 0x1B;
        (*request).cdb[4] = 0x02;
    }

    let mut returned = 0u32;
    let ok = unsafe {
        DeviceIoControl(
            handle,
            IOCTL_SCSI_PASS_THROUGH_DIRECT,
            base.cast(),
            total as u32,
            base.cast(),
            total as u32,
            &mut returned,
            ptr::null_mut(),
        )
    };
    let error = std::io::Error::last_os_error();
    let scsi_status = unsafe { (*request).scsi_status };
    let sense = unsafe { std::slice::from_raw_parts(base.add(header_size), sense_length) };
    close_drive(handle);

    if ok == 0 {
        return Err(format!("pass-through failed: {error}"));
    }
    if scsi_status != 0 {
        return Err(format!(
            "START STOP UNIT rejected, SCSI status {scsi_status:#04x},{}",
            format_sense(sense)
        ));
    }
    Ok(())
}

fn format_sense(sense: &[u8]) -> String {
    if sense.len() < 14 || sense[0] == 0 {
        return " sense=none".to_string();
    }
    format!(
        " sense key={:#04x} asc={:#04x} ascq={:#04x}",
        sense[2] & 0x0F,
        sense[12],
        sense[13]
    )
}
